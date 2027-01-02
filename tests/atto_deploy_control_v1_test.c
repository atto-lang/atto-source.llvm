/*
 * Control endpoint v1 with compiled .atto actors.
 *   test self <dir> <v2 image> <v2 sha256> <v3 image> <v3 sha256>
 *       raw requests, hostile ones included, against an endpoint in this process
 *   test ask <socket> <request>   one raw request to a serving process
 *   test serve <socket> [<store> <base build> [crash]]
 *       a live process for the atto-deploy CLI: 48 actors under constant load.
 *       stdin: "probe" reports what the actors' code did in one full round,
 *       "drop N" loses the next N mutation replies, "quit" checks and exits.
 *       With a store it starts from the recorded image; exit 10 + status if that
 *       fails, and "crash" makes it exit 9 before it reports a good start.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* lstat, setenv, symlink */
#endif
#include "oreslang/runtime/AttoDeployControlV1.h"

#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

extern void oreslang_actor_Counter_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_Counter_on_message(OresActorI64Heap*, uint64_t, uint64_t, int64_t);
extern const AttoActorCodeAbiV1 atto_actor_Counter_abi_v1;
extern const uint64_t atto_actor_Counter_fields_v1[];

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ATTO_CONTROL_FAIL line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define N 48

static AttoActorImageV1 *v1, *image;   /* built in, and what the actors start from */
static AttoActorCohortV1* cohort;
static OresSourceActorId ids[N];
static AttoDeployControlV1* control;
static atomic_int finished;

static void open_cohort(void) {
    CHECK(atto_actor_image_static_v1("Counter", &atto_actor_Counter_abi_v1, atto_actor_Counter_fields_v1,
        oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, &v1) == ATTO_DEPLOY_OK);
    if (!image) image = v1;
    CHECK(atto_actor_cohort_open_v1(image, UINT64_C(0xA770), N, &cohort) == ATTO_DEPLOY_OK);
    for (int i = 0; i < N; ++i) {
        ids[i] = oreslang_source_actor_spawn_id(atto_actor_image_init_v1(image), atto_actor_image_handler_v1(image),
            atto_actor_image_abi_v1(image)->field_count);
        CHECK(oreslang_source_actor_wait_ready_blocking_id(ids[i]) == ORES_SOURCE_ACTOR_STARTUP_READY);
        CHECK(atto_actor_cohort_add_v1(cohort, ids[i], (uint64_t)i) == ATTO_DEPLOY_OK);
    }
}
static void close_all(void) {
    for (int i = 0; i < N; ++i) oreslang_source_actor_stop_id(ids[i]);
    atto_actor_cohort_close_v1(cohort);
    CHECK(atto_deploy_control_close_v1(control) == 0);   /* every loaded image was unloaded */
    CHECK(atto_actor_image_retire_v1(v1) == ATTO_DEPLOY_OK);
}

/* --- serve --------------------------------------------------------------- */

static OresSourceActorMessageReceipt state(int i) {
    OresSourceActorMessageReceipt r;
    CHECK(oreslang_source_actor_message_receipt_id(ids[i], &r));
    return r;
}

/* Sends 1 to every actor in turn. v1 adds it once, v2 twice, and v3 adds it
 * once but answers with the wrong sign. v4 adds it once and answers
 * total * 1000 + the number of messages it has seen itself. */
static void* load(void* unused) {
    static int64_t total[N], seen[N];
    uint64_t rounds = 0;
    char line[64];
    size_t used = 0;
    (void)unused;
    for (int reporting = 0;; ++rounds) {
        int once = 0, twice = 0, wrong = 0;
        for (int i = 0; i < N; ++i) {
            const OresSourceActorMessageReceipt before = state(i);
            OresSourceActorMessageReceipt after = before;
            CHECK(oreslang_source_actor_try_send_id(ids[i], 1));
            while ((after = state(i)).processed_callbacks == before.processed_callbacks) sched_yield();
            CHECK(after.processed_callbacks == before.processed_callbacks + 1);   /* nothing lost or repeated */
            CHECK(after.failed_messages == 0);
            const int bad = after.last_success_result < 0;
            int64_t now = bad ? -after.last_success_result : after.last_success_result;
            if (now > total[i] + 2) {
                now -= ++seen[i];
                CHECK(now % 1000 == 0);
                now /= 1000;
            }
            const int64_t step = now - total[i];
            CHECK(step == 1 || step == 2);                                      /* state survived the switch */
            total[i] = now;
            if (bad) ++wrong; else if (step == 1) ++once; else ++twice;
        }
        if (reporting) {
            printf("probe\tonce=%d\ttwice=%d\twrong=%d\n", once, twice, wrong);
            fflush(stdout);
            reporting = 0;
        }
        struct pollfd in = {.fd = 0, .events = POLLIN};
        while (poll(&in, 1, 0) > 0) {
            char ch;
            CHECK(read(0, &ch, 1) == 1 && used < sizeof line - 1);
            if (ch != '\n') { line[used++] = ch; continue; }
            line[used] = '\0';
            used = 0;
            unsigned count;
            if (strcmp(line, "probe") == 0) { reporting = 1; break; }
            if (strcmp(line, "quit") == 0) {
                printf("bye\trounds=%" PRIu64 "\n", rounds + 1);
                fflush(stdout);
                atomic_store(&finished, 1);
                return NULL;
            }
            CHECK(sscanf(line, "drop %u", &count) == 1);
            atomic_store(&finished, -(int)count);   /* the control thread applies it */
            while (atomic_load(&finished)) sched_yield();
            printf("dropping\n");
            fflush(stdout);
        }
    }
}

static int right_sign(OresSourceActorId actor, const OresSourceActorMessageReceipt* last, void* unused) {
    (void)actor; (void)unused;
    return last->last_success_result >= 0;
}

static int serve(const char* socket_path, const char* store, const char* base, int crash) {
    pthread_t thread;
    CHECK(atto_deploy_control_open_v1(socket_path, &control) == ATTO_DEPLOY_OK);
    if (store) {
        AttoDeployStatusV1 st = atto_deploy_control_use_store_v1(control, store, base);
        if (st == ATTO_DEPLOY_OK) st = atto_deploy_control_restore_v1(control, "counter", "Counter", &image);
        if (st != ATTO_DEPLOY_OK) { CHECK(!image); atto_deploy_control_close_v1(control); return 10 + (int)st; }
    }
    open_cohort();
    CHECK(atto_deploy_control_add_cohort_v1(control, "counter", "Counter", cohort) == ATTO_DEPLOY_OK);
    CHECK(atto_deploy_control_set_health_v1(control, "counter", right_sign, NULL) == ATTO_DEPLOY_OK);
    if (crash) _exit(9);
    if (store) CHECK(atto_deploy_control_started_v1(control) == ATTO_DEPLOY_OK);
    CHECK(pthread_create(&thread, NULL, load, NULL) == 0);
    printf("ready\tpid=%ld\n", (long)getpid());
    fflush(stdout);
    for (int f; (f = atomic_load(&finished)) != 1;) {
        if (f < 0) { atto_deploy_control_drop_replies_v1(control, (unsigned)-f); atomic_store(&finished, 0); }
        CHECK(atto_deploy_control_poll_v1(control, 20) >= 0);
    }
    pthread_join(thread, NULL);
    close_all();
    return 0;
}

/* --- self test ----------------------------------------------------------- */

static char socket_path[108], reply[8192];

static void* poller(void* unused) {
    (void)unused;
    while (!atomic_load(&finished)) CHECK(atto_deploy_control_poll_v1(control, 20) >= 0);
    return NULL;
}
static int dial(void) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    snprintf(a.sun_path, sizeof a.sun_path, "%s", socket_path);
    CHECK(fd >= 0 && connect(fd, (struct sockaddr*)&a, sizeof a) == 0);
    return fd;
}
/* Send raw bytes; returns the reply length, 0 when the endpoint hung up. */
static size_t raw(const char* bytes, size_t size) {
    const int fd = dial();
    size_t used = 0;
    ssize_t n;
#ifdef MSG_NOSIGNAL
    (void)!send(fd, bytes, size, MSG_NOSIGNAL);
#else
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
    (void)!send(fd, bytes, size, 0);
#endif
    while ((n = read(fd, reply + used, sizeof reply - 1 - used)) > 0) used += (size_t)n;
    close(fd);
    reply[used] = '\0';
    CHECK(used == 0 || (used > 4 && strcmp(reply + used - 4, "end\n") == 0));
    return used;
}
static int ask(const char* body) {
    char line[4096];
    int code;
    const int n = snprintf(line, sizeof line, "atto-deploy-control/1\t%s\n", body);
    if (!raw(line, (size_t)n)) return -1;
    CHECK(sscanf(reply, "atto-deploy-control/1\t%d\t", &code) == 1);
    return code;
}
static int has(const char* text) { return strstr(reply, text) != NULL; }
static void issue(char out[64]) {
    unsigned long long ns, seq;
    CHECK(ask("issue\tcounter") == 0 && sscanf(strstr(reply, "operation\t"), "operation\t%llu:%llu", &ns, &seq) == 2);
    snprintf(out, 64, "%llu\t%llu", ns, seq);
}
static unsigned long long epoch(void) { return atto_actor_cohort_epoch_v1(cohort); }
static int change(const char* id, const char* verb, unsigned long long at, const char* rest) {
    char body[2048];
    snprintf(body, sizeof body, "%s\tcounter\t%s\t%llu%s", verb, id, at, rest);
    return ask(body);
}
static int images(int want) {   /* unloading happens right after the reply */
    char text[32];
    snprintf(text, sizeof text, "\nimages\t%d\n", want);
    for (int i = 0; i < 200; ++i) {
        CHECK(ask("inspect") == 0);
        if (has(text)) return 1;
        nanosleep(&(struct timespec){.tv_nsec = 5000000}, NULL);
    }
    return 0;
}

static void socket_rules(const char* dir) {
    AttoDeployControlV1* other = NULL;
    char path[108], open_dir[100];
    struct stat s;
    CHECK(atto_deploy_control_open_v1("relative.sock", &other) == ATTO_DEPLOY_INVALID_ARGUMENT);
    snprintf(open_dir, sizeof open_dir, "%s/open", dir);
    CHECK(mkdir(open_dir, 0700) == 0 && chmod(open_dir, 0750) == 0);
    CHECK((size_t)snprintf(path, sizeof path, "%s/s", open_dir) < sizeof path);
    CHECK(atto_deploy_control_open_v1(path, &other) == ATTO_DEPLOY_INVALID_ARGUMENT);
    /* A file that is not a socket is never removed. */
    CHECK(chmod(open_dir, 0700) == 0);
    fclose(fopen(path, "w"));
    CHECK(atto_deploy_control_open_v1(path, &other) == ATTO_DEPLOY_INVALID_ARGUMENT && stat(path, &s) == 0);
    unlink(path);
    /* A socket left by a dead process is replaced; a live one is not. */
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    const int dead = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(bind(dead, (struct sockaddr*)&a, sizeof a) == 0 && close(dead) == 0);
    CHECK(atto_deploy_control_open_v1(path, &control) == ATTO_DEPLOY_OK);
    CHECK(atto_deploy_control_open_v1(path, &other) == ATTO_DEPLOY_BUSY && !other);
    CHECK(atto_deploy_control_poll_v1(control, 0) >= 0);
    CHECK(atto_deploy_control_close_v1(control) == 0 && stat(path, &s) != 0);
    CHECK(rmdir(open_dir) == 0);
}

static int exists(const char* dir, const char* name) {
    char path[160];
    struct stat s;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    return lstat(path, &s) == 0;
}

/* One of several that open a new service at the same moment. */
#define STARTERS 4
static atomic_int starters;
static void* start_service(void* round) {
    char name[24];
    AttoDeployControlV1* mine = NULL;
    const int k = (int)(intptr_t)round;
    snprintf(name, sizeof name, "together-%d", k);
    atomic_fetch_add(&starters, 1);
    while (atomic_load(&starters) < (k + 1) * STARTERS) sched_yield();
    CHECK(atto_deploy_control_open_service_v1(name, &mine) == ATTO_DEPLOY_OK);
    CHECK(atto_deploy_control_close_v1(mine) == 0);
    return NULL;
}

/* Sockets that are found by the name of a service. */
static void service_rules(const char* dir) {
    char base[80], shop[100], path[160], mine[40], second[40];
    AttoDeployControlV1 *one = NULL, *two = NULL;
    snprintf(base, sizeof base, "%s/d", dir);
    snprintf(shop, sizeof shop, "%s/shop", base);
    snprintf(mine, sizeof mine, "%ld.sock", (long)getpid());
    snprintf(second, sizeof second, "%ld-1.sock", (long)getpid());
    const char* const bad[] = {"", ".", "..", ".lock", "-a", "_a", "Shop", "a/b", "a b", "a\n", "a\xc3\xa4",
                               "1234567890123456789012345678901234567890123456789"};
    CHECK(setenv("ATTO_DEPLOY_DIR", base, 1) == 0);
    for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i)
        CHECK(atto_deploy_control_open_service_v1(bad[i], &one) == ATTO_DEPLOY_INVALID_ARGUMENT && !one);
    CHECK(atto_deploy_control_open_service_v1(NULL, &one) == ATTO_DEPLOY_INVALID_ARGUMENT);
    CHECK(!exists(dir, "d"));

    /* Both directories are made, private. A second endpoint gets another name. */
    CHECK(atto_deploy_control_open_service_v1("shop", &one) == ATTO_DEPLOY_OK);
    struct stat s;
    CHECK(stat(base, &s) == 0 && (s.st_mode & 0777) == 0700 && stat(shop, &s) == 0 && (s.st_mode & 0777) == 0700);
    CHECK(atto_deploy_control_open_service_v1("shop", &two) == ATTO_DEPLOY_OK);
    CHECK(exists(shop, mine) && exists(shop, second));
    CHECK(atto_deploy_control_close_v1(two) == 0 && !exists(shop, second));

    /* What a dead process left is removed. A live socket and other files stay. */
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    CHECK((size_t)snprintf(a.sun_path, sizeof a.sun_path, "%s/99999999.sock", shop) < sizeof a.sun_path);
    const int dead = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(bind(dead, (struct sockaddr*)&a, sizeof a) == 0 && close(dead) == 0);
    snprintf(path, sizeof path, "%s/99999998.sock", shop);
    fclose(fopen(path, "w"));
    CHECK(atto_deploy_control_open_service_v1("shop", &two) == ATTO_DEPLOY_OK);
    CHECK(!exists(shop, "99999999.sock") && exists(shop, "99999998.sock") && exists(shop, mine));
    CHECK(atto_deploy_control_close_v1(two) == 0 && atto_deploy_control_close_v1(one) == 0 && !exists(shop, mine));

    /* Another process is starting, and does not get on. */
    snprintf(path, sizeof path, "%s/.lock", shop);
    const int lock = open(path, O_RDWR);
    CHECK(lock >= 0 && flock(lock, LOCK_EX) == 0);
    CHECK(atto_deploy_control_open_service_v1("shop", &one) == ATTO_DEPLOY_BUSY && !one);
    close(lock);
    /* A lock file that cannot be opened is not a busy one. */
    CHECK(unlink(path) == 0 && symlink("elsewhere", path) == 0);
    CHECK(atto_deploy_control_open_service_v1("shop", &one) == ATTO_DEPLOY_RESOURCE_LIMIT && !one);
    CHECK(!exists(shop, "elsewhere") && unlink(path) == 0);

    /* Nobody is refused because others make the lock file at the same moment. */
    for (int k = 0; k < 50; ++k) {
        pthread_t t[STARTERS];
        for (int i = 0; i < STARTERS; ++i) CHECK(pthread_create(&t[i], NULL, start_service, (void*)(intptr_t)k) == 0);
        for (int i = 0; i < STARTERS; ++i) CHECK(pthread_join(t[i], NULL) == 0);
    }

    /* Directories that others can enter, or that lead elsewhere. */
    CHECK(chmod(shop, 0750) == 0 && atto_deploy_control_open_service_v1("shop", &one) == ATTO_DEPLOY_INVALID_ARGUMENT);
    CHECK(chmod(shop, 0700) == 0 && chmod(base, 0701) == 0);
    CHECK(atto_deploy_control_open_service_v1("shop", &one) == ATTO_DEPLOY_INVALID_ARGUMENT && chmod(base, 0700) == 0);
    snprintf(path, sizeof path, "%s/link", base);
    CHECK(symlink("shop", path) == 0 && atto_deploy_control_open_service_v1("link", &one) == ATTO_DEPLOY_INVALID_ARGUMENT);
    CHECK(setenv("ATTO_DEPLOY_DIR", "relative", 1) == 0);
    CHECK(atto_deploy_control_open_service_v1("shop", &one) == ATTO_DEPLOY_INVALID_ARGUMENT);
    snprintf(path, sizeof path, "%s/%0100d", dir, 0);
    CHECK(setenv("ATTO_DEPLOY_DIR", path, 1) == 0);
    CHECK(atto_deploy_control_open_service_v1("shop", &one) == ATTO_DEPLOY_INVALID_ARGUMENT && unsetenv("ATTO_DEPLOY_DIR") == 0);
}

static void malformed(void) {
    static const char* const bad[] = {
        "", "nope", "inspect\t", "inspect\tcounter", "issue", "issue\tother", "receipt\tcounter\t1", "receipt\tcounter\t1\t0",
        "traffic\tcounter\t1\t1\t1\t10001", "traffic\tcounter\t1\t1\t1\t-1", "traffic\tcounter\t1\t1\t1", "promote\tcounter\t1\t1",
        "promote\tcounter\t1\t1\t1\t1", "promote\tcounter\t1\t18446744073709551616\t1", "promote\tcounter\t+1\t1\t1",
        "stage\tcounter\t1\t1\t1\tabc\t/x", "canary-cancel\tcounter\t1\t1\t1", "canary-start\tcounter\t1\t1\t1\t10000",
        "canary-start\tcounter\t1\t1\t1\t10000\t1,1", "canary-start\tcounter\t1\t1\t1\t10000\t1,1,0,0", "canary-start\tcounter\t1\t1\t1\t1,,10000\t1,1,0",
        "canary-start\tcounter\t1\t1\t1\t10001\t1,1,0", "canary-start\tcounter\t1\t1\t1\t1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,10000\t1,1,0", "a\tb\tc\td\te\tf\tg\th\ti\tj",
    };
    const unsigned long long before = epoch();
    for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) CHECK(ask(bad[i]) == ATTO_DEPLOY_INVALID_ARGUMENT);
    CHECK(raw("GET / HTTP/1.1\n", 15) && has("\t7\tINVALID_ARGUMENT\n"));
    /* These get no answer at all. */
    CHECK(!raw("atto-deploy-control/1\tinspect\nmore\n", 35));
    CHECK(!raw("atto-deploy-control/1\tinspect\0x\n", 32));
    static char large[8192];
    memset(large, 'a', sizeof large);
    CHECK(!raw(large, sizeof large));
    /* A client that never finishes its line holds the endpoint for a bounded time. */
    const int stuck = dial();
    CHECK(write(stuck, "atto", 4) == 4);
    const time_t start = time(NULL);
    CHECK(ask("inspect") == 0 && time(NULL) - start <= ATTO_DEPLOY_CONTROL_IO_MS / 1000 + 2);
    close(stuck);
    /* One that leaves without reading its reply does no harm. */
    const int gone = dial();
    CHECK(write(gone, "atto-deploy-control/1\tinspect\n", 30) == 30 && close(gone) == 0);
    CHECK(ask("inspect") == 0 && epoch() == before);
}

static void lifecycle(const char* v2, const char* v2_sha, const char* v3, const char* v3_sha) {
    char good[1200], wrong[1200], other[1200], id[64], second[64];
    snprintf(good, sizeof good, "\t%s\t%s", v2_sha, v2);
    snprintf(wrong, sizeof wrong, "\t%s\t%s", v3_sha, v2);
    snprintf(other, sizeof other, "\t%s\t%s", v3_sha, v3);
    CHECK(images(0) && has("cohort\tcounter\n") && has("stable\thost\n") && has("candidate\tnone\n") && has("members\t48\n"));

    /* Digest mismatch: nothing loaded, and the ID is still good. */
    issue(id);
    CHECK(change(id, "stage", epoch(), wrong) == ATTO_DEPLOY_INVALID_ARTIFACT && has("ran\t0\n") && images(0));
    CHECK(change(id, "stage", epoch() + 1, good) == ATTO_DEPLOY_STALE_EPOCH && images(0));

    /* Source actors have no drain that could be cancelled. */
    char drained[1200];
    snprintf(drained, sizeof drained, "%s\tdrain:cancel", good);
    CHECK(change(id, "stage", epoch(), drained) == ATTO_DEPLOY_INVALID_ARGUMENT && has("ran\t1\n") && images(0));
    CHECK(has("drain_policy\t1\n") && !has("drain\t"));
    issue(id);
    /* Nor can their versions be compared. */
    CHECK(change(id, "compare", epoch(), "\t5\t1") == ATTO_DEPLOY_INVALID_ARGUMENT && has("ran\t1\n") && has("kind\tcompare\n"));
    issue(id);
    /* Nor do they keep a state from before an upgrade. */
    CHECK(change(id, "restore", epoch(), "\t5") == ATTO_DEPLOY_INVALID_ARGUMENT && has("ran\t1\n") && has("kind\trestore\n") && has("restored\t0\ncarried\t0\n"));
    CHECK(ask("inspect") == 0 && has("restore\t1\n"));
    issue(id);

    /* The reply is lost. The resend reports the first run and loads nothing. */
    atto_deploy_control_drop_replies_v1(control, 1);
    CHECK(change(id, "stage", epoch(), good) == -1);
    CHECK(change(id, "stage", epoch(), good) == 0 && has("ran\t1\nreplayed\t1\nkind\tstage\n"));
    CHECK(images(1) && has("candidate\t") && has(v2_sha));
    CHECK(change(id, "stage", epoch(), other) == ATTO_DEPLOY_OPERATION_CONFLICT && has("ran\t0\n") && images(1));
    CHECK(change(id, "promote", epoch(), "") == ATTO_DEPLOY_OPERATION_CONFLICT);

    /* A second candidate is refused, recorded, and its image unloaded again. */
    issue(second);
    CHECK(change(second, "stage", epoch(), other) == ATTO_DEPLOY_BUSY && has("ran\t1\n") && has("result\tBUSY\n") && images(1));

    const unsigned long long staged = epoch();
    issue(id);
    atto_deploy_control_drop_replies_v1(control, 1);
    CHECK(change(id, "traffic", staged, "\t1000") == -1 && epoch() == staged + 1);
    CHECK(change(id, "traffic", staged, "\t1000") == 0 && has("replayed\t1\n") && epoch() == staged + 1);
    char body[128];
    snprintf(body, sizeof body, "receipt\tcounter\t%s", id);
    CHECK(ask(body) == 0 && has("kind\ttraffic\n") && has("candidate_bps\t1000\n"));
    issue(id);
    CHECK(change(id, "traffic", staged, "\t5000") == ATTO_DEPLOY_STALE_EPOCH && epoch() == staged + 1);
    issue(id);
    CHECK(change(id, "abort", epoch(), "") == ATTO_DEPLOY_BUSY);
    issue(id);
    CHECK(change(id, "promote", epoch(), "") == ATTO_DEPLOY_BUSY);

    /* The host may also change routing itself; inspect then admits it no longer knows. */
    CHECK(atto_actor_cohort_set_traffic_v1(cohort, 0, epoch(), NULL) == ATTO_DEPLOY_OK);
    CHECK(ask("inspect") == 0 && has("candidate_bps\tunknown\n") && has("candidate\tunknown\n") && has("on_candidate\t0\n"));
    issue(id);
    CHECK(change(id, "abort", epoch(), "") == 0);
    /* Old code can only be unloaded once every actor that ran it has taken a turn. */
    for (int i = 0; i < N; ++i) oreslang_source_actor_send_id(ids[i], 1);
    CHECK(images(0));

    /* IDs of another process or cohort. */
    CHECK(ask("receipt\tcounter\t12345\t1") == ATTO_DEPLOY_OUTCOME_UNKNOWN && has("ran\t0\n"));
    CHECK(ask("promote\tcounter\t12345\t1\t1") == ATTO_DEPLOY_OUTCOME_UNKNOWN);
    /* The first ID fell out of the 32 kept receipts: refused, not run again. */
    issue(id);
    for (int i = 0; i < 40; ++i) { issue(second); CHECK(change(second, "traffic", epoch(), "\t0") == 0); }
    CHECK(change(id, "stage", epoch(), good) == ATTO_DEPLOY_RECEIPT_EXPIRED && images(0));
}

int main(int argc, char** argv) {
    if (argc >= 3 && strcmp(argv[1], "serve") == 0)
        return serve(argv[2], argc > 4 ? argv[3] : NULL, argc > 4 ? argv[4] : NULL, argc > 5);
    if (argc == 4 && strcmp(argv[1], "ask") == 0) {
        CHECK((size_t)snprintf(socket_path, sizeof socket_path, "%s", argv[2]) < sizeof socket_path);
        CHECK(ask(argv[3]) >= 0);
        fputs(reply, stdout);
        return 0;
    }
    CHECK(argc == 7 && strcmp(argv[1], "self") == 0);
    pthread_t thread;
    socket_rules(argv[2]);
    service_rules(argv[2]);
    open_cohort();
    CHECK((size_t)snprintf(socket_path, sizeof socket_path, "%s/c.sock", argv[2]) < sizeof socket_path);
    CHECK(atto_deploy_control_open_v1(socket_path, &control) == ATTO_DEPLOY_OK);
    CHECK(atto_deploy_control_add_cohort_v1(control, "bad name", "Counter", cohort) == ATTO_DEPLOY_INVALID_ARGUMENT);
    CHECK(atto_deploy_control_add_cohort_v1(control, "counter", "Counter", cohort) == ATTO_DEPLOY_OK);
    CHECK(atto_deploy_control_add_cohort_v1(control, "counter", "Counter", cohort) == ATTO_DEPLOY_BUSY);
    CHECK(pthread_create(&thread, NULL, poller, NULL) == 0);
    malformed();
    lifecycle(argv[3], argv[4], argv[5], argv[6]);
    atomic_store(&finished, 1);
    pthread_join(thread, NULL);
    close_all();
    puts("ATTO_DEPLOY_CONTROL_SELF_PASS actors=48");
    return 0;
}
