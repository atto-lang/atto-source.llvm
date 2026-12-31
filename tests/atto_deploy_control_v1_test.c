/*
 * Control endpoint v1 with compiled .atto actors.
 *   test self <dir> <v2 image> <v2 sha256> <v3 image> <v3 sha256>
 *       raw requests, hostile ones included, against an endpoint in this process
 *   test serve <socket>
 *       a live process for the atto-deploy CLI: 48 actors under constant load.
 *       stdin: "probe" reports what the actors' code did in one full round,
 *       "drop N" loses the next N mutation replies, "quit" checks and exits.
 */
#include "oreslang/runtime/AttoDeployControlV1.h"

#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static AttoActorImageV1* v1;
static AttoActorCohortV1* cohort;
static OresSourceActorId ids[N];
static AttoDeployControlV1* control;
static atomic_int finished;

static void open_cohort(void) {
    CHECK(atto_actor_image_static_v1("Counter", &atto_actor_Counter_abi_v1, atto_actor_Counter_fields_v1,
        oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, &v1) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_cohort_open_v1(v1, UINT64_C(0xA770), N, &cohort) == ATTO_DEPLOY_OK);
    for (int i = 0; i < N; ++i) {
        ids[i] = oreslang_source_actor_spawn_id(oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, 1);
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
 * once but answers with the wrong sign. */
static void* load(void* unused) {
    static int64_t total[N];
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
            const int64_t now = bad ? -after.last_success_result : after.last_success_result;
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

static int serve(const char* socket_path) {
    pthread_t thread;
    open_cohort();
    CHECK(atto_deploy_control_open_v1(socket_path, &control) == ATTO_DEPLOY_OK);
    CHECK(atto_deploy_control_add_cohort_v1(control, "counter", "Counter", cohort) == ATTO_DEPLOY_OK);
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

static void malformed(void) {
    static const char* const bad[] = {
        "", "nope", "inspect\t", "inspect\tcounter", "issue", "issue\tother", "receipt\tcounter\t1", "receipt\tcounter\t1\t0",
        "traffic\tcounter\t1\t1\t1\t10001", "traffic\tcounter\t1\t1\t1\t-1", "traffic\tcounter\t1\t1\t1", "promote\tcounter\t1\t1",
        "promote\tcounter\t1\t1\t1\t1", "promote\tcounter\t1\t18446744073709551616\t1", "promote\tcounter\t+1\t1\t1",
        "stage\tcounter\t1\t1\t1\tabc\t/x", "a\tb\tc\td\te\tf\tg\th\ti\tj",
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
    if (argc == 3 && strcmp(argv[1], "serve") == 0) return serve(argv[2]);
    CHECK(argc == 7 && strcmp(argv[1], "self") == 0);
    pthread_t thread;
    socket_rules(argv[2]);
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
