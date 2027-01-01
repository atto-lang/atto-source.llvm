/* See AttoDeployControlV1.h. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* struct ucred */
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE   /* getpeereid */
#endif
#include "oreslang/runtime/AttoDeployControlV1.h"
#include "oreslang/runtime/AttoDeployStoreV1.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define PROTOCOL "atto-deploy-control/1"
#define NAME_MAX_BYTES 63
#define TYPE_MAX_BYTES 127
#define MAX_FIELDS 9
#define CANARY_TICK_MS 50

typedef struct { int known; int from_host; uint8_t sha[32]; } ImageName;

/* Which image a stage operation named, so that a resend matches its receipt
 * without loading the file again. The pointer is only ever compared. */
typedef struct { uint64_t sequence; uint8_t sha[32]; AttoActorImageV1* image; uint64_t id; } StageRecord;

typedef struct {
    char name[NAME_MAX_BYTES + 1];
    char type[TYPE_MAX_BYTES + 1];
    const AttoDeployTargetV1* ops;
    void* target;
    /* Routing as of `epoch`. If the host changes the cohort directly the epoch
     * moves on, and inspect reports these as unknown. */
    uint64_t epoch;
    uint32_t bps;
    ImageName stable, candidate;
    uint64_t key_argument; /* what the candidate's actors are chosen by; 0: their address */
    /* What the store holds for this cohort. */
    ImageName saved;
    int saved_damaged;
    uint64_t starts;
    int unsaved;   /* `stable` was promoted here and is not recorded yet */
    StageRecord stages[ATTO_DEPLOY_RECEIPT_CAPACITY];
    /* The automatic canary started here, and its latest report. */
    int canary_runs;
    uint32_t canary_steps;
    int canary_held;
    AttoCanaryReportV1 canary;
    AttoDeployHealthV1 healthy;
    void* health_context;
    /* A resent start must carry its first start time to match its receipt. */
    struct { uint64_t sequence, now; } canary_starts[ATTO_DEPLOY_RECEIPT_CAPACITY];
} Cohort;

/* `restored` names the cohort a recorded image was loaded for. Its first actors
 * hold no lease on it, so it stays loaded until close. */
typedef struct Loaded {
    AttoActorImageV1* image;
    uint64_t id;
    uint8_t sha[32];
    const AttoDeployTargetV1* ops;
    void* target;
    struct Loaded* next;
    char restored[NAME_MAX_BYTES + 1];
} Loaded;

struct AttoDeployControlV1 {
    int fd;
    /* The connection whose request is being read; -1: none. */
    int client;
    int64_t client_deadline;
    size_t used;
    char line[ATTO_DEPLOY_CONTROL_MAX_REQUEST];
    dev_t dev;
    ino_t ino;
    char path[sizeof(((struct sockaddr_un*)0)->sun_path)];
    Cohort cohorts[ATTO_DEPLOY_CONTROL_MAX_COHORTS];
    size_t count;
    Loaded* loaded;
    int store;   /* -1: none */
    char store_path[PATH_MAX - 80];   /* leaves room for a file name */
    char base[ATTO_DEPLOY_STORE_TEXT + 1];
#ifdef ATTO_DEPLOY_CONTROL_TESTING
    unsigned drop;
#endif
};

typedef struct { char* data; size_t used, size; int failed; } Reply;

static void put(Reply* r, const char* format, ...) {
    va_list args;
    if (r->failed) return;
    for (;;) {
        va_start(args, format);
        const int n = vsnprintf(r->data + r->used, r->size - r->used, format, args);
        va_end(args);
        if (n < 0) { r->failed = 1; return; }
        if ((size_t)n < r->size - r->used) { r->used += (size_t)n; return; }
        char* more = realloc(r->data, r->size * 2 + (size_t)n);
        if (!more) { r->failed = 1; return; }
        r->data = more;
        r->size = r->size * 2 + (size_t)n;
    }
}

static const char* status_name(AttoDeployStatusV1 s) {
    switch (s) {
        case ATTO_DEPLOY_OK: return "OK";
        case ATTO_DEPLOY_INVALID_ARTIFACT: return "INVALID_ARTIFACT";
        case ATTO_DEPLOY_INCOMPATIBLE: return "INCOMPATIBLE";
        case ATTO_DEPLOY_STALE_EPOCH: return "STALE_EPOCH";
        case ATTO_DEPLOY_BUSY: return "BUSY";
        case ATTO_DEPLOY_NO_CANDIDATE: return "NO_CANDIDATE";
        case ATTO_DEPLOY_BAD_MEMBER: return "BAD_MEMBER";
        case ATTO_DEPLOY_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
        case ATTO_DEPLOY_RESOURCE_LIMIT: return "RESOURCE_LIMIT";
        case ATTO_DEPLOY_ROLLBACK_UNAVAILABLE: return "ROLLBACK_UNAVAILABLE";
        case ATTO_DEPLOY_NO_ELIGIBLE_ROUTE: return "NO_ELIGIBLE_ROUTE";
        case ATTO_DEPLOY_OPERATION_CONFLICT: return "OPERATION_CONFLICT";
        case ATTO_DEPLOY_RECEIPT_EXPIRED: return "RECEIPT_EXPIRED";
        case ATTO_DEPLOY_OUTCOME_UNKNOWN: return "OUTCOME_UNKNOWN";
    }
    return "UNRECOGNIZED";
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* 1 when fd is ready, 0 at the deadline, -1 on error. */
static int wait_fd(int fd, short events, int64_t deadline) {
    for (;;) {
        const int64_t left = deadline - now_ms();
        struct pollfd p = {.fd = fd, .events = events};
        const int n = poll(&p, 1, left > 0 ? (int)left : 0);
        if (n > 0) return 1;
        if (n == 0) return 0;
        if (errno != EINTR) return -1;
    }
}

static int set_flags(int fd) {
    const int status = fcntl(fd, F_GETFL);
    return status >= 0 && fcntl(fd, F_SETFL, status | O_NONBLOCK) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

static int same_user(int fd) {
#if defined(__linux__)
    struct ucred peer;
    socklen_t size = sizeof peer;
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.uid == geteuid();
#else
    uid_t uid;
    gid_t gid;
    return getpeereid(fd, &uid, &gid) == 0 && uid == geteuid();
#endif
}

/* --- open ---------------------------------------------------------------- */

static int private_directory(const char* socket_path) {
    char dir[sizeof(((struct sockaddr_un*)0)->sun_path)];
    struct stat s;
    snprintf(dir, sizeof dir, "%s", socket_path);
    char* slash = strrchr(dir, '/');
    if (slash == dir) slash++;
    *slash = '\0';
    return stat(dir, &s) == 0 && S_ISDIR(s.st_mode) && s.st_uid == geteuid() && (s.st_mode & 077) == 0;
}

/* Only a socket of ours that refuses connections is removed. */
static AttoDeployStatusV1 remove_dead_socket(const struct sockaddr_un* address) {
    struct stat s;
    if (lstat(address->sun_path, &s) != 0) return errno == ENOENT ? ATTO_DEPLOY_OK : ATTO_DEPLOY_INVALID_ARGUMENT;
    if (!S_ISSOCK(s.st_mode) || s.st_uid != geteuid()) return ATTO_DEPLOY_INVALID_ARGUMENT;
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return ATTO_DEPLOY_RESOURCE_LIMIT;
    const int ready = set_flags(fd);
    const int dead = ready && connect(fd, (const struct sockaddr*)address, sizeof *address) != 0 && errno == ECONNREFUSED;
    close(fd);
    return dead && unlink(address->sun_path) == 0 ? ATTO_DEPLOY_OK : ATTO_DEPLOY_BUSY;
}

AttoDeployStatusV1 atto_deploy_control_open_v1(const char* path, AttoDeployControlV1** out) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (!out) return ATTO_DEPLOY_INVALID_ARGUMENT;
    *out = NULL;
    if (!path || path[0] != '/' || strlen(path) >= sizeof address.sun_path || !private_directory(path))
        return ATTO_DEPLOY_INVALID_ARGUMENT;
    memcpy(address.sun_path, path, strlen(path) + 1);
    const AttoDeployStatusV1 st = remove_dead_socket(&address);
    if (st != ATTO_DEPLOY_OK) return st;
    AttoDeployControlV1* c = calloc(1, sizeof *c);
    if (!c) return ATTO_DEPLOY_RESOURCE_LIMIT;
    memcpy(c->path, path, strlen(path) + 1);
    c->store = c->client = -1;
    c->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct stat s;
    if (c->fd < 0 || !set_flags(c->fd)) goto fail;
    if (bind(c->fd, (struct sockaddr*)&address, sizeof address) != 0) goto fail;
    if (listen(c->fd, 8) != 0 || lstat(path, &s) != 0) { unlink(path); goto fail; }
    c->dev = s.st_dev;
    c->ino = s.st_ino;
    *out = c;
    return ATTO_DEPLOY_OK;
fail:
    if (c->fd >= 0) close(c->fd);
    free(c);
    return ATTO_DEPLOY_RESOURCE_LIMIT;
}

static Cohort* find(AttoDeployControlV1* c, const char* name) {
    for (size_t i = 0; i < c->count; ++i) if (strcmp(c->cohorts[i].name, name) == 0) return &c->cohorts[i];
    return NULL;
}

/* Names and types are written into replies, so no tabs or newlines. */
static int plain_text(const char* s, size_t max, const char* extra) {
    size_t n = 0;
    if (!s) return 0;
    for (; s[n]; ++n) {
        const char ch = s[n];
        if (n == max || !((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || strchr(extra, ch)))
            return 0;
    }
    return n > 0;
}

/* --- cohorts of source actors --------------------------------------------- */

static AttoDeployStatusV1 cohort_load(void* cohort, const char* path, const uint8_t sha[32], const char* type,
                                      AttoActorImageV1** image, uint64_t* id) {
    (void)cohort;
    const AttoDeployStatusV1 st = atto_actor_image_load_verified_v1(path, sha, type, image);
    if (st == ATTO_DEPLOY_OK) *id = atto_actor_image_id_v1(*image);
    return st;
}
static AttoDeployStatusV1 cohort_retire(void* cohort, AttoActorImageV1* image) {
    (void)cohort;
    return atto_actor_image_retire_v1(image);
}
static uint64_t cohort_epoch(void* cohort) { return atto_actor_cohort_epoch_v1(cohort); }
static AttoDeployStatusV1 cohort_health(void* cohort, AttoDeployHealthReportV1* out) {
    return atto_actor_cohort_health_v1(cohort, NULL, NULL, out);
}
static AttoDeployStatusV1 cohort_canary_tick(void* cohort, uint64_t now, AttoCanaryReportV1* out) {
    return atto_actor_cohort_canary_tick_v1(cohort, now, out);
}
static AttoDeployStatusV1 cohort_issue(void* cohort, AttoDeployOperationIdV1* out) {
    return atto_actor_cohort_operation_issue_v1(cohort, out);
}
static AttoDeployStatusV1 cohort_submit(void* cohort, AttoDeployOperationIdV1 id, const AttoDeployRequestV1* q,
                                        AttoDeployOperationReceiptV1* out) {
    return atto_actor_cohort_operation_submit_v1(cohort, id, q, out);
}
static AttoDeployStatusV1 cohort_status(void* cohort, AttoDeployOperationIdV1 id, AttoDeployOperationReceiptV1* out) {
    return atto_actor_cohort_operation_status_v1(cohort, id, out);
}
static const AttoDeployTargetV1 cohort_ops = {
    cohort_load, cohort_retire, cohort_epoch, cohort_health, cohort_canary_tick, cohort_issue, cohort_submit, cohort_status};

static uint64_t epoch_of(const Cohort* e) { return e->ops->epoch(e->target); }

static ImageName named(const uint8_t sha[32]) {
    ImageName image = {.known = 1};
    memcpy(image.sha, sha, 32);
    return image;
}

static int names_image(const ImageName* image, const uint8_t sha[32]) {
    return image->known && !image->from_host && memcmp(image->sha, sha, 32) == 0;
}
static int in_use(void* control, const uint8_t sha[32]) {
    const AttoDeployControlV1* c = control;
    for (size_t i = 0; i < c->count; ++i)
        if (names_image(&c->cohorts[i].stable, sha) || names_image(&c->cohorts[i].candidate, sha)) return 1;
    return 0;
}
static void sweep(AttoDeployControlV1* c) { if (c->store >= 0) atto_deploy_store_sweep_v1(c->store, in_use, c); }

AttoDeployStatusV1 atto_deploy_control_add_cohort_v1(
        AttoDeployControlV1* c, const char* name, const char* type, AttoActorCohortV1* cohort) {
    return plain_text(type, TYPE_MAX_BYTES, "_") ? atto_deploy_control_add_target_v1(c, name, type, &cohort_ops, cohort)
                                                 : ATTO_DEPLOY_INVALID_ARGUMENT;
}

AttoDeployStatusV1 atto_deploy_control_add_target_v1(
        AttoDeployControlV1* c, const char* name, const char* type, const AttoDeployTargetV1* ops, void* target) {
    if (!c || !ops || !target || !plain_text(name, NAME_MAX_BYTES, "._-") || !plain_text(type, TYPE_MAX_BYTES, "._"))
        return ATTO_DEPLOY_INVALID_ARGUMENT;
    if (find(c, name)) return ATTO_DEPLOY_BUSY;
    if (c->count == ATTO_DEPLOY_CONTROL_MAX_COHORTS) return ATTO_DEPLOY_RESOURCE_LIMIT;
    Cohort* e = &c->cohorts[c->count++];
    memcpy(e->name, name, strlen(name) + 1);
    memcpy(e->type, type, strlen(type) + 1);
    e->ops = ops;
    e->target = target;
    e->epoch = epoch_of(e);
    e->stable = (ImageName){.known = 1, .from_host = 1};
    if (c->store < 0) return ATTO_DEPLOY_OK;
    AttoDeployRecordV1 record;
    const int got = atto_deploy_store_read_v1(c->store, name, &record);
    e->saved_damaged = got < 0;
    if (got == 1 && strcmp(record.base, c->base) == 0) {
        e->saved = named(record.sha);
        e->starts = record.starts;
    }
    for (Loaded** at = &c->loaded; *at; at = &(*at)->next) {
        Loaded* node = *at;
        if (strcmp(node->restored, name) != 0) continue;
        const ImageName restored = named(node->sha);
        /* Still in use: the host opened its cohort with it. */
        if (node->ops->retire(node->target, node->image) == ATTO_DEPLOY_BUSY) e->stable = restored;
        else { *at = node->next; free(node); }
        break;
    }
    return ATTO_DEPLOY_OK;
}

/* --- automatic canary ---------------------------------------------------- */

AttoDeployStatusV1 atto_deploy_control_set_health_v1(
        AttoDeployControlV1* c, const char* name, AttoDeployHealthV1 healthy, void* context) {
    Cohort* e = c && name ? find(c, name) : NULL;
    if (!e) return ATTO_DEPLOY_INVALID_ARGUMENT;
    if (e->canary_runs) return ATTO_DEPLOY_BUSY;
    e->healthy = healthy;
    e->health_context = context;
    return ATTO_DEPLOY_OK;
}

static void save_promoted(AttoDeployControlV1* c);

/* One controller step for each canary started here. Returns how many still run. */
static int run_canaries(AttoDeployControlV1* c) {
    int running = 0;
    for (size_t i = 0; i < c->count; ++i) {
        Cohort* e = &c->cohorts[i];
        if (!e->canary_runs) continue;
        const int current = epoch_of(e) == e->epoch;
        (void)e->ops->canary_tick(e->target, (uint64_t)now_ms(), &e->canary);
        if (current) {
            e->epoch = e->canary.routing_epoch;
            e->bps = e->canary.candidate_bps;
        }
        if (e->canary.phase == ATTO_CANARY_RUNNING || e->canary.phase == ATTO_CANARY_ROLLING_BACK) { running++; continue; }
        e->canary_runs = 0;
        if (current && e->canary.phase == ATTO_CANARY_PROMOTED) { e->stable = e->candidate; e->unsaved = 1; }
        if (current && e->canary.phase != ATTO_CANARY_HALTED) e->candidate = (ImageName){0};
        save_promoted(c);
        sweep(c);
    }
    return running;
}

/* --- store --------------------------------------------------------------- */

AttoDeployStatusV1 atto_deploy_control_use_store_v1(AttoDeployControlV1* c, const char* directory, const char* base) {
    if (!c || c->store >= 0 || c->count || !directory || directory[0] != '/'
        || strlen(directory) >= sizeof c->store_path || !plain_text(base, ATTO_DEPLOY_STORE_TEXT, "._-"))
        return ATTO_DEPLOY_INVALID_ARGUMENT;
    const int store = atto_deploy_store_open_v1(directory);
    if (store < 0) return store == -2 ? ATTO_DEPLOY_BUSY : ATTO_DEPLOY_INVALID_ARGUMENT;
    c->store = store;
    memcpy(c->store_path, directory, strlen(directory) + 1);
    memcpy(c->base, base, strlen(base) + 1);
    sweep(c);   /* images left by a crash */
    return ATTO_DEPLOY_OK;
}

AttoDeployStatusV1 atto_deploy_control_restore_v1(
        AttoDeployControlV1* c, const char* name, const char* type, AttoActorImageV1** out) {
    if (out) *out = NULL;
    return plain_text(type, TYPE_MAX_BYTES, "_") ? atto_deploy_control_restore_target_v1(c, name, type, &cohort_ops, NULL, out)
                                                 : ATTO_DEPLOY_INVALID_ARGUMENT;
}

AttoDeployStatusV1 atto_deploy_control_restore_target_v1(
        AttoDeployControlV1* c, const char* name, const char* type, const AttoDeployTargetV1* ops, void* target,
        AttoActorImageV1** out) {
    if (!out) return ATTO_DEPLOY_INVALID_ARGUMENT;
    *out = NULL;
    if (!c || !ops || c->store < 0 || !plain_text(name, NAME_MAX_BYTES, "._-") || !plain_text(type, TYPE_MAX_BYTES, "._")
        || find(c, name))
        return ATTO_DEPLOY_INVALID_ARGUMENT;
    for (const Loaded* p = c->loaded; p; p = p->next) if (strcmp(p->restored, name) == 0) return ATTO_DEPLOY_BUSY;
    AttoDeployRecordV1 record;
    const int got = atto_deploy_store_read_v1(c->store, name, &record);
    if (got < 0) return ATTO_DEPLOY_INVALID_ARTIFACT;
    if (got == 0) return ATTO_DEPLOY_OK;
    if (strcmp(record.base, c->base) != 0) {
        if (!atto_deploy_store_remove_v1(c->store, name)) return ATTO_DEPLOY_RESOURCE_LIMIT;
        sweep(c);
        return ATTO_DEPLOY_OK;
    }
    if (strcmp(record.type, type) != 0) return ATTO_DEPLOY_INVALID_ARTIFACT;
    if (record.starts >= ATTO_DEPLOY_CONTROL_START_ATTEMPTS) return ATTO_DEPLOY_OK;
    /* Counted before any code of the image runs. */
    record.starts++;
    Loaded* node = calloc(1, sizeof *node);
    if (!node || !atto_deploy_store_write_v1(c->store, name, &record)) { free(node); return ATTO_DEPLOY_RESOURCE_LIMIT; }
    char hex[65], path[PATH_MAX];
    atto_deploy_hex_v1(record.sha, hex);
    snprintf(path, sizeof path, "%s/%s.image", c->store_path, hex);
    const AttoDeployStatusV1 st = ops->load(target, path, record.sha, type, &node->image, &node->id);
    if (st != ATTO_DEPLOY_OK) { free(node); return st; }
    node->ops = ops;
    node->target = target;
    memcpy(node->sha, record.sha, 32);
    memcpy(node->restored, name, strlen(name) + 1);
    node->next = c->loaded;
    c->loaded = node;
    *out = node->image;
    return ATTO_DEPLOY_OK;
}

static int same_image(const ImageName* a, const ImageName* b) {
    return a->known && b->known && a->from_host == b->from_host && memcmp(a->sha, b->sha, 32) == 0;
}

static int save(AttoDeployControlV1* c, Cohort* e, const ImageName* image) {
    AttoDeployRecordV1 record = {.starts = 0};
    memcpy(record.base, c->base, sizeof record.base);
    memcpy(record.type, e->type, sizeof e->type);
    memcpy(record.sha, image->sha, 32);
    if (!atto_deploy_store_write_v1(c->store, e->name, &record)) return 0;
    e->saved = *image;
    e->saved_damaged = 0;
    e->starts = 0;
    return 1;
}

AttoDeployStatusV1 atto_deploy_control_started_v1(AttoDeployControlV1* c) {
    if (!c || c->store < 0) return ATTO_DEPLOY_INVALID_ARGUMENT;
    AttoDeployStatusV1 st = ATTO_DEPLOY_OK;
    for (size_t i = 0; i < c->count; ++i) {
        Cohort* e = &c->cohorts[i];
        if (e->starts && same_image(&e->saved, &e->stable) && !save(c, e, &e->stable)) st = ATTO_DEPLOY_RESOURCE_LIMIT;
    }
    return st;
}

/* Record promotions, including any that could not be written earlier. */
static void save_promoted(AttoDeployControlV1* c) {
    if (c->store < 0) return;
    for (size_t i = 0; i < c->count; ++i) {
        Cohort* e = &c->cohorts[i];
        if (e->unsaved && epoch_of(e) == e->epoch && save(c, e, &e->stable)) e->unsaved = 0;
    }
}

/* --- requests ------------------------------------------------------------ */

static int parse_u64(const char* s, uint64_t* out) {
    uint64_t v = 0;
    if (!*s) return 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return 0;
        const uint64_t digit = (uint64_t)(*s - '0');
        if (v > (UINT64_MAX - digit) / 10) return 0;
        v = v * 10 + digit;
    }
    *out = v;
    return 1;
}

static void put_image(Reply* r, const char* key, const ImageName* image, int current) {
    if (!current) { put(r, "%s\tunknown\n", key); return; }
    if (!image->known) { put(r, "%s\tnone\n", key); return; }
    if (image->from_host) { put(r, "%s\thost\n", key); return; }
    char hex[65];
    atto_deploy_hex_v1(image->sha, hex);
    put(r, "%s\t%s\n", key, hex);
}

/* What the next process will run. */
static void put_after_restart(const Cohort* e, Reply* r) {
    static const ImageName host = {.known = 1, .from_host = 1};
    const int restores = e->saved.known && e->starts < ATTO_DEPLOY_CONTROL_START_ATTEMPTS;
    put_image(r, "after_restart", restores ? &e->saved : &host, !e->saved_damaged);
    if (e->starts) put(r, "unconfirmed_starts\t%" PRIu64 "\n", e->starts);
}

static void head(Reply* r, AttoDeployStatusV1 st) { put(r, PROTOCOL "\t%d\t%s\n", (int)st, status_name(st)); }

static void inspect(AttoDeployControlV1* c, Reply* r) {
    head(r, ATTO_DEPLOY_OK);
    put(r, "pid\t%ld\nheld_canary\t1\nrollout_key\t1\nimages\t%zu\n", (long)getpid(), atto_deploy_control_images_v1(c));
    for (size_t i = 0; i < c->count; ++i) {
        const Cohort* e = &c->cohorts[i];
        AttoDeployHealthReportV1 h = {0};
        const uint64_t epoch = epoch_of(e);
        (void)e->ops->health(e->target, &h);
        put(r, "cohort\t%s\nactor_type\t%s\nepoch\t%" PRIu64 "\n", e->name, e->type, epoch);
        if (epoch == e->epoch) put(r, "candidate_bps\t%" PRIu32 "\n", e->bps);
        else put(r, "candidate_bps\tunknown\n");
        put(r, "members\t%zu\non_candidate\t%zu\nstable_unhealthy\t%zu\ncandidate_unhealthy\t%zu\n",
            h.stable_members + h.candidate_members, h.candidate_members, h.stable_unhealthy, h.candidate_unhealthy);
        put_image(r, "stable", &e->stable, epoch == e->epoch);
        put_image(r, "candidate", &e->candidate, epoch == e->epoch);
        if (epoch == e->epoch && e->candidate.known && e->key_argument) put(r, "key\targument:%" PRIu64 "\n", e->key_argument);
        put_after_restart(e, r);
        if (e->canary.phase != ATTO_CANARY_IDLE) {
            static const char* const phases[] = {"idle", "running", "rolling-back", "promoted", "rolled-back", "halted"};
            put(r, "canary\t%s\ncanary_step\t%" PRIu32 "/%" PRIu32 "\ncanary_samples\t%" PRIu64 "\ncanary_failures\t%" PRIu64 "\n",
                phases[e->canary.phase], e->canary.step + 1, e->canary_steps, e->canary.samples, e->canary.failures);
            if (e->canary_held) put(r, "canary_waiting\t%d\n", e->canary.waiting != 0);
        }
    }
}

/* A receipt means the operation ran (perhaps earlier). No receipt lines mean
 * that nothing ran for this request. */
static void put_receipt(Reply* r, AttoDeployStatusV1 st, const AttoDeployOperationReceiptV1* got) {
    static const char* const kinds[] = {"none", "stage", "traffic", "promote", "abort", "canary-start", "canary-cancel", "canary-continue"};
    head(r, st);
    if (!got->operation.sequence) { put(r, "ran\t0\n"); return; }
    put(r, "ran\t1\nreplayed\t%d\nkind\t%s\noperation\t%" PRIu64 ":%" PRIu64 "\nresult\t%s\n", got->replayed != 0,
        got->kind >= 1 && got->kind <= 7 ? kinds[got->kind] : "unknown",
        got->operation.namespace_id, got->operation.sequence, status_name(got->status));
    put(r, "epoch\t%" PRIu64 "\ncandidate_bps\t%" PRIu32 "\nmembers\t%zu\non_candidate\t%zu\n",
        got->routing.routing_epoch, got->routing.candidate_bps, got->routing.members, got->routing.on_candidate);
    put(r, "moved_to_candidate\t%zu\nmoved_to_stable\t%zu\n",
        got->routing.moved_to_candidate, got->routing.moved_to_stable);
}

static void remember(Cohort* e, const AttoDeployOperationReceiptV1* got, uint64_t before, const uint8_t* sha, uint64_t key_argument) {
    if (!got->operation.sequence || got->replayed || before != e->epoch) return;
    e->epoch = got->routing.routing_epoch;
    e->bps = got->routing.candidate_bps;
    if (got->status != ATTO_DEPLOY_OK) return;
    if (got->kind == ATTO_DEPLOY_OP_STAGE) {
        e->candidate = named(sha);
        e->key_argument = key_argument;
        e->canary = (AttoCanaryReportV1){.phase = ATTO_CANARY_IDLE};
    } else if (got->kind == ATTO_DEPLOY_OP_PROMOTE) {
        e->stable = e->candidate;
        e->unsaved = 1;
        e->candidate = (ImageName){0};
    } else if (got->kind == ATTO_DEPLOY_OP_ABORT) {
        e->candidate = (ImageName){0};
    }
}

static AttoDeployStatusV1 stage(AttoDeployControlV1* c, Cohort* e, AttoDeployOperationIdV1 id, uint64_t epoch,
                                const uint8_t sha[32], const char* path, uint64_t key_argument,
                                AttoDeployOperationReceiptV1* got) {
    AttoDeployRequestV1 q = {.kind = ATTO_DEPLOY_OP_STAGE, .expected_epoch = epoch, .key_argument = key_argument};
    StageRecord* record = &e->stages[id.sequence % ATTO_DEPLOY_RECEIPT_CAPACITY];
    AttoDeployStatusV1 st = e->ops->status(e->target, id, got);
    if (st == ATTO_DEPLOY_OK) {
        /* Already ran. Another digest leaves candidate_id 0, which conflicts. */
        if (record->sequence == id.sequence && memcmp(record->sha, sha, 32) == 0) {
            q.candidate = record->image;
            q.candidate_id = record->id;
        }
        return e->ops->submit(e->target, id, &q, got);
    }
    if (st != ATTO_DEPLOY_OUTCOME_UNKNOWN) return st;
    /* Do not run image constructors for a request that is bound to be refused. */
    if (epoch == epoch_of(e)) {
        char copy[PATH_MAX];
        if (c->store >= 0) {
            const int copied = atto_deploy_store_copy_v1(c->store, path);
            if (copied != 1) return copied < 0 ? ATTO_DEPLOY_RESOURCE_LIMIT : ATTO_DEPLOY_INVALID_ARTIFACT;
            snprintf(copy, sizeof copy, "%s/" ATTO_DEPLOY_STORE_INCOMING, c->store_path);
            path = copy;
        }
        Loaded* node = calloc(1, sizeof *node);
        st = node ? e->ops->load(e->target, path, sha, e->type, &node->image, &node->id) : ATTO_DEPLOY_RESOURCE_LIMIT;
        if (st != ATTO_DEPLOY_OK) {
            if (c->store >= 0) atto_deploy_store_discard_v1(c->store);
            free(node);
            return st;
        }
        node->ops = e->ops;
        node->target = e->target;
        memcpy(node->sha, sha, 32);
        node->next = c->loaded;
        c->loaded = node;
        if (c->store >= 0 && !atto_deploy_store_keep_v1(c->store, sha)) return ATTO_DEPLOY_RESOURCE_LIMIT;
        q.candidate = node->image;
        q.candidate_id = node->id;
    } else {
        return ATTO_DEPLOY_STALE_EPOCH;
    }
    const uint64_t before = epoch_of(e);
    st = e->ops->submit(e->target, id, &q, got);
    if (got->operation.sequence) {
        *record = (StageRecord){.sequence = id.sequence, .image = q.candidate, .id = q.candidate_id};
        memcpy(record->sha, sha, 32);
    }
    remember(e, got, before, sha, key_argument);
    return st;
}

/* "100,1000,10000" and "<samples per step>,<milliseconds per step>,<failures allowed>",
 * then ",held" for a canary that waits for canary-continue after each step. */
static int parse_policy(char* steps, char* limits, AttoCanaryPolicyV1* p) {
    uint64_t v[ATTO_CANARY_MAX_STEPS] = {0};
    size_t n = 0;
    for (char *at = steps, *next; at; at = next, ++n) {
        next = strchr(at, ',');
        if (next) *next++ = '\0';
        if (n == ATTO_CANARY_MAX_STEPS || !parse_u64(at, &v[n]) || v[n] > ATTO_DEPLOY_BPS_TOTAL) return 0;
        p->steps_bps[n] = (uint32_t)v[n];
    }
    p->step_count = (uint32_t)n;
    char* const held = strstr(limits, ",held");
    if (held && !held[5]) { *held = '\0'; p->held = 1; }
    n = 0;
    for (char *at = limits, *next; at; at = next, ++n) {
        next = strchr(at, ',');
        if (next) *next++ = '\0';
        if (n == 3 || !parse_u64(at, &v[n]) || v[n] > INT64_MAX) return 0;
    }
    p->min_samples = v[0];
    p->max_ticks = v[1];
    p->max_failures = v[2];
    return n == 3;
}

static AttoDeployStatusV1 canary(Cohort* e, AttoDeployOperationIdV1 id, AttoDeployRequestV1* q,
                                 AttoDeployOperationReceiptV1* got) {
    const size_t slot = id.sequence % ATTO_DEPLOY_RECEIPT_CAPACITY;
    if (q->kind == ATTO_DEPLOY_OP_CANARY_START) {
        q->policy.healthy = e->healthy;
        q->policy.context = e->health_context;
        q->now = e->canary_starts[slot].sequence == id.sequence ? e->canary_starts[slot].now : (uint64_t)now_ms();
    }
    const uint64_t before = epoch_of(e);
    const AttoDeployStatusV1 st = e->ops->submit(e->target, id, q, got);
    if (!got->operation.sequence || got->replayed) return st;
    if (q->kind == ATTO_DEPLOY_OP_CANARY_START) {
        e->canary_starts[slot].sequence = id.sequence;
        e->canary_starts[slot].now = q->now;
        if (st == ATTO_DEPLOY_OK) {
            e->canary_runs = 1;
            e->canary_steps = q->policy.step_count;
            e->canary_held = q->policy.held;
            e->canary = (AttoCanaryReportV1){.phase = ATTO_CANARY_RUNNING};
        }
    }
    remember(e, got, before, NULL, 0);
    return st;
}

/* "argument:1" and so on. */
static int parse_key(const char* text, uint64_t* argument) {
    return strncmp(text, "argument:", 9) == 0 && parse_u64(text + 9, argument) && *argument;
}

/* Returns 1 if the request was a mutation. */
static int answer(AttoDeployControlV1* c, char* line, Reply* r) {
    char* f[MAX_FIELDS];
    int n = 0;
    for (char* p = line; p;) {
        if (n == MAX_FIELDS) { head(r, ATTO_DEPLOY_INVALID_ARGUMENT); return 0; }
        f[n++] = p;
        p = strchr(p, '\t');
        if (p) *p++ = '\0';
    }
    if (n >= 2 && strcmp(f[0], PROTOCOL) == 0) {
        const char* verb = f[1];
        if (n == 2 && strcmp(verb, "inspect") == 0) { inspect(c, r); return 0; }
        Cohort* e = n >= 3 ? find(c, f[2]) : NULL;
        if (n >= 3 && !e) { head(r, ATTO_DEPLOY_INVALID_ARGUMENT); put(r, "ran\t0\nerror\tunknown cohort\n"); return 0; }
        AttoDeployOperationIdV1 id = {0};
        if (n == 3 && strcmp(verb, "issue") == 0) {
            const AttoDeployStatusV1 st = e->ops->issue(e->target, &id);
            head(r, st);
            if (st == ATTO_DEPLOY_OK) put(r, "operation\t%" PRIu64 ":%" PRIu64 "\n", id.namespace_id, id.sequence);
            return 0;
        }
        AttoDeployOperationReceiptV1 got = {0};
        const int has_id = n >= 5 && parse_u64(f[3], &id.namespace_id) && parse_u64(f[4], &id.sequence) && id.sequence;
        if (has_id && n == 5 && strcmp(verb, "receipt") == 0) {
            const AttoDeployStatusV1 st = e->ops->status(e->target, id, &got);
            put_receipt(r, st, &got);
            return 0;
        }
        if (has_id && n == 5 && strcmp(verb, "canary-cancel") == 0) {
            AttoDeployRequestV1 q = {.kind = ATTO_DEPLOY_OP_CANARY_CANCEL};
            const AttoDeployStatusV1 st = canary(e, id, &q, &got);
            put_receipt(r, st, &got);
            return 1;
        }
        uint64_t epoch = 0, bps = 0, key_argument = 0;
        uint8_t sha[32];
        if (has_id && n >= 6 && parse_u64(f[5], &epoch)) {
            AttoDeployRequestV1 q = {.expected_epoch = epoch};
            if ((n == 8 || (n == 9 && parse_key(f[8], &key_argument))) && strcmp(verb, "stage") == 0
                && atto_deploy_unhex_v1(f[6], sha) && f[7][0] == '/') {
                const AttoDeployStatusV1 st = stage(c, e, id, epoch, sha, f[7], key_argument, &got);
                put_receipt(r, st, &got);
                return 1;
            }
            if (n == 8 && strcmp(verb, "canary-start") == 0 && parse_policy(f[6], f[7], &q.policy)) {
                q.kind = ATTO_DEPLOY_OP_CANARY_START;
                const AttoDeployStatusV1 st = canary(e, id, &q, &got);
                put_receipt(r, st, &got);
                return 1;
            }
            if (n == 7 && strcmp(verb, "traffic") == 0 && parse_u64(f[6], &bps) && bps <= ATTO_DEPLOY_BPS_TOTAL) {
                q.kind = ATTO_DEPLOY_OP_SET_TRAFFIC;
                q.candidate_bps = (uint32_t)bps;
            } else if (n == 6 && strcmp(verb, "canary-continue") == 0) q.kind = ATTO_DEPLOY_OP_CANARY_CONTINUE;
            else if (n == 6 && strcmp(verb, "promote") == 0) q.kind = ATTO_DEPLOY_OP_PROMOTE;
            else if (n == 6 && strcmp(verb, "abort") == 0) q.kind = ATTO_DEPLOY_OP_ABORT;
            if (q.kind) {
                const uint64_t before = epoch_of(e);
                const AttoDeployStatusV1 st = e->ops->submit(e->target, id, &q, &got);
                remember(e, &got, before, NULL, 0);
                put_receipt(r, st, &got);
                if (q.kind == ATTO_DEPLOY_OP_PROMOTE && got.operation.sequence) {
                    save_promoted(c);
                    put_image(r, "stable", &e->stable, epoch_of(e) == e->epoch);
                    put_after_restart(e, r);
                }
                return 1;
            }
        }
    }
    head(r, ATTO_DEPLOY_INVALID_ARGUMENT);
    put(r, "ran\t0\nerror\tmalformed request\n");
    return 0;
}

/* --- poll ---------------------------------------------------------------- */

/* Read what has arrived. 1: one whole request. 0: wait for more. -1: give up. */
static int read_request(AttoDeployControlV1* c) {
    for (;;) {
        const ssize_t n = recv(c->client, c->line + c->used, sizeof c->line - c->used, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n <= 0) return -1;
        c->used += (size_t)n;
        char* end = memchr(c->line, '\n', c->used);
        if (end) {
            /* Exactly one request, and no NUL that would hide part of it. */
            if (end != c->line + c->used - 1 || memchr(c->line, '\0', c->used)) return -1;
            *end = '\0';
            return 1;
        }
        if (c->used == sizeof c->line) return -1;
    }
}

static void write_all(int fd, const char* data, size_t size, int64_t deadline) {
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;   /* SO_NOSIGPIPE is set instead */
#endif
    while (size) {
        if (wait_fd(fd, POLLOUT, deadline) != 1) return;
        const ssize_t n = send(fd, data, size, flags);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return;   /* the controller can look the receipt up */
        data += n;
        size -= (size_t)n;
    }
}

static void unload_unused(AttoDeployControlV1* c, int closing) {
    for (Loaded** at = &c->loaded; *at;) {
        Loaded* node = *at;
        if ((node->restored[0] && !closing) || node->ops->retire(node->target, node->image) == ATTO_DEPLOY_BUSY) { at = &node->next; continue; }
        *at = node->next;
        free(node);
    }
}

static void serve(AttoDeployControlV1* c) {
    Reply r = {.data = malloc(1024), .size = 1024};
    if (!r.data) return;
    save_promoted(c);
    const int mutation = answer(c, c->line, &r);
    if (mutation) sweep(c);
    put(&r, "end\n");   /* a reply without it was cut short */
    int send_it = !r.failed;
#ifdef ATTO_DEPLOY_CONTROL_TESTING
    if (mutation && c->drop) { c->drop--; send_it = 0; }
#endif
    if (send_it) write_all(c->client, r.data, r.used, now_ms() + ATTO_DEPLOY_CONTROL_IO_MS);
    free(r.data);
}

/* 1: a client is connected. 0: it left before that, or a passing shortage. */
static int take_client(AttoDeployControlV1* c) {
    const int fd = accept(c->fd, NULL, NULL);
    if (fd < 0) return errno == EBADF || errno == EINVAL || errno == ENOTSOCK ? -1 : 0;
#ifdef SO_NOSIGPIPE
    const int on = 1;
    const int quiet = setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on) == 0;
#else
    const int quiet = 1;
#endif
    if (!quiet || !set_flags(fd) || !same_user(fd)) { close(fd); return 0; }
    c->client = fd;
    c->used = 0;
    c->client_deadline = now_ms() + ATTO_DEPLOY_CONTROL_IO_MS;
    return 1;
}

static void drop_client(AttoDeployControlV1* c) {
    if (c->client >= 0) close(c->client);
    c->client = -1;
}

int atto_deploy_control_poll_v1(AttoDeployControlV1* c, int timeout_ms) {
    if (!c || timeout_ms < 0) return -1;
    const int64_t deadline = now_ms() + timeout_ms;
    int result = 0;
    for (;;) {
        const int running = run_canaries(c);
        int64_t until = now_ms() + CANARY_TICK_MS;
        if (!running || until > deadline) until = deadline;
        const int reading = c->client >= 0;
        if (reading && until > c->client_deadline) until = c->client_deadline;
        const int ready = wait_fd(reading ? c->client : c->fd, POLLIN, until);
        if (reading) {
            const int got = ready == 1 ? read_request(c) : ready == 0 && now_ms() < c->client_deadline ? 0 : -1;
            if (got == 1) {
                serve(c);
                (void)run_canaries(c);   /* a cancel takes effect before its image is unloaded */
            }
            if (got) { drop_client(c); result = 1; break; }
        } else if (ready == 1) {
            result = take_client(c);
            if (result <= 0) break;
            result = 0;
            continue;   /* its request is usually there already */
        } else if (ready < 0) {
            result = -1;
            break;
        }
        if (now_ms() >= deadline) break;
    }
    unload_unused(c, 0);
    return result;
}

size_t atto_deploy_control_images_v1(const AttoDeployControlV1* c) {
    size_t n = 0;
    for (const Loaded* p = c ? c->loaded : NULL; p; p = p->next) ++n;
    return n;
}

size_t atto_deploy_control_close_v1(AttoDeployControlV1* c) {
    if (!c) return 0;
    drop_client(c);
    struct stat s;
    /* Not if another process has replaced it. */
    if (lstat(c->path, &s) == 0 && s.st_dev == c->dev && s.st_ino == c->ino) unlink(c->path);
    close(c->fd);
    unload_unused(c, 1);
    if (c->store >= 0) close(c->store);
    const size_t left = atto_deploy_control_images_v1(c);
    while (c->loaded) { Loaded* node = c->loaded; c->loaded = node->next; free(node); }
    free(c);
    return left;
}

#ifdef ATTO_DEPLOY_CONTROL_TESTING
void atto_deploy_control_drop_replies_v1(AttoDeployControlV1* c, unsigned count) { c->drop = count; }
#endif
