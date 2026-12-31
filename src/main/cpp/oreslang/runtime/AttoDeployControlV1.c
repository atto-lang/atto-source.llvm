/* See AttoDeployControlV1.h. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* struct ucred */
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE   /* getpeereid */
#endif
#include "oreslang/runtime/AttoDeployControlV1.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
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
#define MAX_FIELDS 8

typedef struct { int known; int from_host; uint8_t sha[32]; } ImageName;

/* Which image a stage operation named, so that a resend matches its receipt
 * without loading the file again. The pointer is only ever compared. */
typedef struct { uint64_t sequence; uint8_t sha[32]; AttoActorImageV1* image; uint64_t id; } StageRecord;

typedef struct {
    char name[NAME_MAX_BYTES + 1];
    char type[TYPE_MAX_BYTES + 1];
    AttoActorCohortV1* cohort;
    /* Routing as of `epoch`. If the host changes the cohort directly the epoch
     * moves on, and inspect reports these as unknown. */
    uint64_t epoch;
    uint32_t bps;
    ImageName stable, candidate;
    StageRecord stages[ATTO_DEPLOY_RECEIPT_CAPACITY];
} Cohort;

typedef struct Loaded { AttoActorImageV1* image; struct Loaded* next; } Loaded;

struct AttoDeployControlV1 {
    int fd;
    dev_t dev;
    ino_t ino;
    char path[sizeof(((struct sockaddr_un*)0)->sun_path)];
    Cohort cohorts[ATTO_DEPLOY_CONTROL_MAX_COHORTS];
    size_t count;
    Loaded* loaded;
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

AttoDeployStatusV1 atto_deploy_control_add_cohort_v1(
        AttoDeployControlV1* c, const char* name, const char* type, AttoActorCohortV1* cohort) {
    if (!c || !cohort || !plain_text(name, NAME_MAX_BYTES, "._-") || !plain_text(type, TYPE_MAX_BYTES, "_"))
        return ATTO_DEPLOY_INVALID_ARGUMENT;
    if (find(c, name)) return ATTO_DEPLOY_BUSY;
    if (c->count == ATTO_DEPLOY_CONTROL_MAX_COHORTS) return ATTO_DEPLOY_RESOURCE_LIMIT;
    Cohort* e = &c->cohorts[c->count++];
    memcpy(e->name, name, strlen(name) + 1);
    memcpy(e->type, type, strlen(type) + 1);
    e->cohort = cohort;
    e->epoch = atto_actor_cohort_epoch_v1(cohort);
    e->stable = (ImageName){.known = 1, .from_host = 1};
    return ATTO_DEPLOY_OK;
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

static int parse_sha(const char* s, uint8_t out[32]) {
    if (strlen(s) != 64) return 0;
    for (int i = 0; i < 64; ++i) {
        const char ch = s[i];
        const int v = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
        if (v < 0) return 0;
        out[i / 2] = (uint8_t)(i % 2 ? out[i / 2] | v : v << 4);
    }
    return 1;
}

static void put_image(Reply* r, const char* key, const ImageName* image, int current) {
    if (!current) { put(r, "%s\tunknown\n", key); return; }
    if (!image->known) { put(r, "%s\tnone\n", key); return; }
    if (image->from_host) { put(r, "%s\thost\n", key); return; }
    put(r, "%s\t", key);
    for (int i = 0; i < 32; ++i) put(r, "%02x", image->sha[i]);
    put(r, "\n");
}

static void head(Reply* r, AttoDeployStatusV1 st) { put(r, PROTOCOL "\t%d\t%s\n", (int)st, status_name(st)); }

static void inspect(AttoDeployControlV1* c, Reply* r) {
    head(r, ATTO_DEPLOY_OK);
    put(r, "pid\t%ld\nimages\t%zu\n", (long)getpid(), atto_deploy_control_images_v1(c));
    for (size_t i = 0; i < c->count; ++i) {
        const Cohort* e = &c->cohorts[i];
        AttoDeployHealthReportV1 h = {0};
        const uint64_t epoch = atto_actor_cohort_epoch_v1(e->cohort);
        (void)atto_actor_cohort_health_v1(e->cohort, NULL, NULL, &h);
        put(r, "cohort\t%s\nactor_type\t%s\nepoch\t%" PRIu64 "\n", e->name, e->type, epoch);
        if (epoch == e->epoch) put(r, "candidate_bps\t%" PRIu32 "\n", e->bps);
        else put(r, "candidate_bps\tunknown\n");
        put(r, "members\t%zu\non_candidate\t%zu\nstable_unhealthy\t%zu\ncandidate_unhealthy\t%zu\n",
            h.stable_members + h.candidate_members, h.candidate_members, h.stable_unhealthy, h.candidate_unhealthy);
        put_image(r, "stable", &e->stable, epoch == e->epoch);
        put_image(r, "candidate", &e->candidate, epoch == e->epoch);
    }
}

/* A receipt means the operation ran (perhaps earlier). No receipt lines mean
 * that nothing ran for this request. */
static void put_receipt(Reply* r, AttoDeployStatusV1 st, const AttoDeployOperationReceiptV1* got) {
    static const char* const kinds[] = {"none", "stage", "traffic", "promote", "abort", "canary-start", "canary-cancel"};
    head(r, st);
    if (!got->operation.sequence) { put(r, "ran\t0\n"); return; }
    put(r, "ran\t1\nreplayed\t%d\nkind\t%s\noperation\t%" PRIu64 ":%" PRIu64 "\nresult\t%s\n", got->replayed != 0,
        got->kind >= 1 && got->kind <= 6 ? kinds[got->kind] : "unknown",
        got->operation.namespace_id, got->operation.sequence, status_name(got->status));
    put(r, "epoch\t%" PRIu64 "\ncandidate_bps\t%" PRIu32 "\nmembers\t%zu\non_candidate\t%zu\n",
        got->routing.routing_epoch, got->routing.candidate_bps, got->routing.members, got->routing.on_candidate);
    put(r, "moved_to_candidate\t%zu\nmoved_to_stable\t%zu\n",
        got->routing.moved_to_candidate, got->routing.moved_to_stable);
}

static void remember(Cohort* e, const AttoDeployOperationReceiptV1* got, uint64_t before, const uint8_t* sha) {
    if (!got->operation.sequence || got->replayed || before != e->epoch) return;
    e->epoch = got->routing.routing_epoch;
    e->bps = got->routing.candidate_bps;
    if (got->status != ATTO_DEPLOY_OK) return;
    if (got->kind == ATTO_DEPLOY_OP_STAGE) {
        e->candidate = (ImageName){.known = 1};
        memcpy(e->candidate.sha, sha, 32);
    } else if (got->kind == ATTO_DEPLOY_OP_PROMOTE) {
        e->stable = e->candidate;
        e->candidate = (ImageName){0};
    } else if (got->kind == ATTO_DEPLOY_OP_ABORT) {
        e->candidate = (ImageName){0};
    }
}

static AttoDeployStatusV1 stage(AttoDeployControlV1* c, Cohort* e, AttoDeployOperationIdV1 id, uint64_t epoch,
                                const uint8_t sha[32], const char* path, AttoDeployOperationReceiptV1* got) {
    AttoDeployRequestV1 q = {.kind = ATTO_DEPLOY_OP_STAGE, .expected_epoch = epoch};
    StageRecord* record = &e->stages[id.sequence % ATTO_DEPLOY_RECEIPT_CAPACITY];
    AttoDeployStatusV1 st = atto_actor_cohort_operation_status_v1(e->cohort, id, got);
    if (st == ATTO_DEPLOY_OK) {
        /* Already ran. Another digest leaves candidate_id 0, which conflicts. */
        if (record->sequence == id.sequence && memcmp(record->sha, sha, 32) == 0) {
            q.candidate = record->image;
            q.candidate_id = record->id;
        }
        return atto_actor_cohort_operation_submit_v1(e->cohort, id, &q, got);
    }
    if (st != ATTO_DEPLOY_OUTCOME_UNKNOWN) return st;
    /* Do not run image constructors for a request that is bound to be refused. */
    if (epoch == atto_actor_cohort_epoch_v1(e->cohort)) {
        Loaded* node = malloc(sizeof *node);
        if (!node) return ATTO_DEPLOY_RESOURCE_LIMIT;
        st = atto_actor_image_load_verified_v1(path, sha, e->type, &node->image);
        if (st != ATTO_DEPLOY_OK) { free(node); return st; }
        node->next = c->loaded;
        c->loaded = node;
        q.candidate = node->image;
        q.candidate_id = atto_actor_image_id_v1(node->image);
    } else {
        return ATTO_DEPLOY_STALE_EPOCH;
    }
    const uint64_t before = atto_actor_cohort_epoch_v1(e->cohort);
    st = atto_actor_cohort_operation_submit_v1(e->cohort, id, &q, got);
    if (got->operation.sequence) {
        *record = (StageRecord){.sequence = id.sequence, .image = q.candidate, .id = q.candidate_id};
        memcpy(record->sha, sha, 32);
    }
    remember(e, got, before, sha);
    return st;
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
            const AttoDeployStatusV1 st = atto_actor_cohort_operation_issue_v1(e->cohort, &id);
            head(r, st);
            if (st == ATTO_DEPLOY_OK) put(r, "operation\t%" PRIu64 ":%" PRIu64 "\n", id.namespace_id, id.sequence);
            return 0;
        }
        AttoDeployOperationReceiptV1 got = {0};
        const int has_id = n >= 5 && parse_u64(f[3], &id.namespace_id) && parse_u64(f[4], &id.sequence) && id.sequence;
        if (has_id && n == 5 && strcmp(verb, "receipt") == 0) {
            const AttoDeployStatusV1 st = atto_actor_cohort_operation_status_v1(e->cohort, id, &got);
            put_receipt(r, st, &got);
            return 0;
        }
        uint64_t epoch = 0, bps = 0;
        uint8_t sha[32];
        if (has_id && n >= 6 && parse_u64(f[5], &epoch)) {
            AttoDeployRequestV1 q = {.expected_epoch = epoch};
            if (n == 8 && strcmp(verb, "stage") == 0 && parse_sha(f[6], sha) && f[7][0] == '/') {
                const AttoDeployStatusV1 st = stage(c, e, id, epoch, sha, f[7], &got);
                put_receipt(r, st, &got);
                return 1;
            }
            if (n == 7 && strcmp(verb, "traffic") == 0 && parse_u64(f[6], &bps) && bps <= ATTO_DEPLOY_BPS_TOTAL) {
                q.kind = ATTO_DEPLOY_OP_SET_TRAFFIC;
                q.candidate_bps = (uint32_t)bps;
            } else if (n == 6 && strcmp(verb, "promote") == 0) q.kind = ATTO_DEPLOY_OP_PROMOTE;
            else if (n == 6 && strcmp(verb, "abort") == 0) q.kind = ATTO_DEPLOY_OP_ABORT;
            if (q.kind) {
                const uint64_t before = atto_actor_cohort_epoch_v1(e->cohort);
                const AttoDeployStatusV1 st = atto_actor_cohort_operation_submit_v1(e->cohort, id, &q, &got);
                remember(e, &got, before, NULL);
                put_receipt(r, st, &got);
                return 1;
            }
        }
    }
    head(r, ATTO_DEPLOY_INVALID_ARGUMENT);
    put(r, "ran\t0\nerror\tmalformed request\n");
    return 0;
}

/* --- poll ---------------------------------------------------------------- */

static int read_line(int fd, char* line, int64_t deadline) {
    size_t used = 0;
    while (used < ATTO_DEPLOY_CONTROL_MAX_REQUEST) {
        if (wait_fd(fd, POLLIN, deadline) != 1) return 0;
        const ssize_t n = recv(fd, line + used, ATTO_DEPLOY_CONTROL_MAX_REQUEST - used, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return 0;
        used += (size_t)n;
        char* end = memchr(line, '\n', used);
        if (end) {
            /* Exactly one request, and no NUL that would hide part of it. */
            if (end != line + used - 1 || memchr(line, '\0', used)) return 0;
            *end = '\0';
            return 1;
        }
    }
    return 0;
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

static void unload_unused(AttoDeployControlV1* c) {
    for (Loaded** at = &c->loaded; *at;) {
        Loaded* node = *at;
        if (atto_actor_image_retire_v1(node->image) == ATTO_DEPLOY_BUSY) { at = &node->next; continue; }
        *at = node->next;
        free(node);
    }
}

static void serve(AttoDeployControlV1* c, int fd) {
    char line[ATTO_DEPLOY_CONTROL_MAX_REQUEST];
    if (!same_user(fd) || !read_line(fd, line, now_ms() + ATTO_DEPLOY_CONTROL_IO_MS)) return;
    Reply r = {.data = malloc(1024), .size = 1024};
    if (!r.data) return;
    const int mutation = answer(c, line, &r);
    put(&r, "end\n");   /* a reply without it was cut short */
    int send_it = !r.failed;
#ifdef ATTO_DEPLOY_CONTROL_TESTING
    if (mutation && c->drop) { c->drop--; send_it = 0; }
#else
    (void)mutation;
#endif
    if (send_it) write_all(fd, r.data, r.used, now_ms() + ATTO_DEPLOY_CONTROL_IO_MS);
    free(r.data);
}

int atto_deploy_control_poll_v1(AttoDeployControlV1* c, int timeout_ms) {
    if (!c || timeout_ms < 0) return -1;
    int result = wait_fd(c->fd, POLLIN, now_ms() + timeout_ms);
    if (result == 1) {
        const int fd = accept(c->fd, NULL, NULL);
        if (fd >= 0) {
#ifdef SO_NOSIGPIPE
            const int on = 1;
            const int quiet = setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on) == 0;
#else
            const int quiet = 1;
#endif
            if (quiet && set_flags(fd)) serve(c, fd);
            close(fd);
        } else {
            /* The client left before accept, or a passing shortage. */
            result = errno == EBADF || errno == EINVAL || errno == ENOTSOCK ? -1 : 0;
        }
    }
    unload_unused(c);
    return result;
}

size_t atto_deploy_control_images_v1(const AttoDeployControlV1* c) {
    size_t n = 0;
    for (const Loaded* p = c ? c->loaded : NULL; p; p = p->next) ++n;
    return n;
}

size_t atto_deploy_control_close_v1(AttoDeployControlV1* c) {
    if (!c) return 0;
    struct stat s;
    /* Not if another process has replaced it. */
    if (lstat(c->path, &s) == 0 && s.st_dev == c->dev && s.st_ino == c->ino) unlink(c->path);
    close(c->fd);
    unload_unused(c);
    const size_t left = atto_deploy_control_images_v1(c);
    while (c->loaded) { Loaded* node = c->loaded; c->loaded = node->next; free(node); }
    free(c);
    return left;
}

#ifdef ATTO_DEPLOY_CONTROL_TESTING
void atto_deploy_control_drop_replies_v1(AttoDeployControlV1* c, unsigned count) { c->drop = count; }
#endif
