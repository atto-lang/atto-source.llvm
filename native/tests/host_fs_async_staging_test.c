#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int pause_next, entered, resume;
static atomic_int calls;
static atomic_int fail_next;
static void *tracked_malloc(size_t size) {
    atomic_fetch_add(&calls, 1);
    if (atomic_exchange(&fail_next, 0)) return NULL;
    pthread_mutex_lock(&gate);
    if (pause_next) {
        pause_next = 0;
        entered = 1;
        pthread_cond_broadcast(&changed);
        while (!resume) pthread_cond_wait(&changed, &gate);
    }
    pthread_mutex_unlock(&gate);
    return malloc(size);
}
#define malloc tracked_malloc
#include "../src/host_fs_async.c"
#undef malloc
#ifdef NDEBUG
#undef NDEBUG
#include <assert.h>
#endif

int atto_fs_broker_read(atto_fs_broker *b, uint64_t t, uint64_t g,
                       const char *p, unsigned char *out, size_t cap, size_t *got) {
    (void)b; (void)t; (void)g; (void)p;
    assert(cap >= 1u);
    out[0] = 42u;
    *got = 1u;
    return 0;
}
int atto_fs_broker_write(atto_fs_broker *b, uint64_t t, uint64_t g,
                        const char *p, const unsigned char *in, size_t len) {
    (void)b; (void)t; (void)g; (void)p; (void)in; (void)len;
    abort();
}
int atto_fs_broker_publish_read(atto_fs_broker *b, uint64_t t, uint64_t g,
                               const char *p, const unsigned char *in, size_t len,
                               unsigned char *out, size_t cap) {
    (void)b; (void)t; (void)g; (void)p;
    assert(len <= cap);
    memcpy(out, in, len);
    return 0;
}
typedef struct submit_context {
    atto_fs_async_service *service;
    atto_fs_host_actor actor;
    uint64_t ticket;
    int rc;
} submit_context;
static void *submit_thread(void *arg) {
    submit_context *c = arg;
    for (unsigned i = 0; i < 1000000u; ++i) {
        c->rc = atto_fs_async_submit_read(c->service, &c->actor, "data/input",
                                         ATTO_FS_MAX_BYTES, &c->ticket);
        if (c->rc != -EAGAIN) break;
        if ((i & 255u) == 0u) sched_yield();
    }
    return NULL;
}
static int submit_retry(submit_context *c) {
    for (unsigned i = 0; i < 1000000u; ++i) {
        int rc = atto_fs_async_submit_read(c->service, &c->actor, "data/input",
                                          16u, &c->ticket);
        if (rc != -EAGAIN) return rc;
        if ((i & 255u) == 0u) sched_yield();
    }
    return -ETIMEDOUT;
}
static void settle(submit_context *c) {
    unsigned char out[16] = {0};
    size_t got = 0;
    int rc = -EAGAIN;
    for (unsigned i = 0; i < 1000000u && rc == -EAGAIN; ++i) {
        rc = atto_fs_async_poll(c->service, &c->actor, c->ticket,
                                out, sizeof(out), &got);
        if ((i & 255u) == 0u) sched_yield();
    }
    assert(rc == 0 && got == 1u && out[0] == 42u);
}
typedef struct budget_attempt {
    atto_fs_async_budget *budget;
    atto_fs_broker *broker;
    atto_fs_host_actor actor;
    atto_fs_async_service *service;
    int rc;
} budget_attempt;
static void *try_create(void *arg) {
    budget_attempt *a = arg;
    a->rc = atto_fs_async_create_budgeted(&a->service, a->broker, &a->actor,
                                         1u, a->budget);
    return NULL;
}
static void test_budget(void) {
    atto_fs_broker broker = {0};
    broker.tenant_id = 7u;
    broker.generation = 3u;
    broker.policy_layer_count = ATTO_FS_POLICY_LAYER_COUNT;
    const size_t charge = atto_fs_async_reservation_bytes(1u);
    assert(charge > ATTO_FS_MAX_BYTES);
    assert(atto_fs_async_reservation_bytes(0u) == 0u);
    assert(atto_fs_async_reservation_bytes(ATTO_FS_ASYNC_MAX_JOBS + 1u) == 0u);
    assert(atto_fs_async_reservation_bytes(2u) > charge);
    atto_fs_async_budget *budget = NULL;
    assert(atto_fs_async_budget_create(&budget, 7u, 3u, charge) == 0);
    const atto_fs_host_actor actor = {7u, 3u, 50u, 1u};
    atto_fs_async_service *service = NULL;
    /* Invalid underlying broker admission must roll back its reservation. */
    broker.policy_layer_count = 0u;
    assert(atto_fs_async_create_budgeted(&service, &broker, &actor, 1u, budget) == -EACCES);
    assert(service == NULL);
    broker.policy_layer_count = ATTO_FS_POLICY_LAYER_COUNT;
    const atto_fs_host_actor stale = {7u, 2u, 50u, 1u};
    assert(atto_fs_async_create_budgeted(&service, &broker, &stale, 1u, budget) == -EACCES);
    assert(service == NULL);
    /* Eight creators compete for precisely one reservation. Hold every
     * success until all creators have returned; no timing-based assertion. */
    budget_attempt attempts[8] = {0};
    pthread_t threads[8];
    for (unsigned i = 0; i < 8u; ++i) {
        attempts[i].budget = budget;
        attempts[i].broker = &broker;
        attempts[i].actor = (atto_fs_host_actor){7u, 3u, 100u + i, 1u};
        assert(pthread_create(&threads[i], NULL, try_create, &attempts[i]) == 0);
    }
    unsigned successes = 0;
    unsigned winner = 0;
    for (unsigned i = 0; i < 8u; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
        if (attempts[i].rc == 0) {
            ++successes;
            winner = i;
            assert(attempts[i].service != NULL);
        } else {
            assert(attempts[i].rc == -ENOSPC && attempts[i].service == NULL);
        }
    }
    assert(successes == 1u);
    assert(atto_fs_async_budget_destroy(budget) == -EBUSY);
    assert(atto_fs_async_revoke_actor(attempts[winner].service, &attempts[winner].actor) == 0);
    assert(atto_fs_async_create_budgeted(&service, &broker, &actor, 1u, budget) == -ENOSPC);
    assert(service == NULL);
    atto_fs_async_destroy(attempts[winner].service);
    assert(atto_fs_async_create_budgeted(&service, &broker, &actor, 1u, budget) == 0);
    submit_context request = { .service = service, .actor = actor };
    assert(submit_retry(&request) == 0);
    settle(&request);
    atto_fs_async_destroy(service);
    assert(atto_fs_async_budget_destroy(budget) == 0);
}
int main(void) {
    test_budget();
    atomic_store(&calls, 0); /* isolate the staging allocation counter */
    atto_fs_broker broker = {0};
    broker.tenant_id = 7u;
    broker.generation = 3u;
    broker.policy_layer_count = ATTO_FS_POLICY_LAYER_COUNT;
    submit_context c = { .actor = {7u, 3u, 55u, 9u} };
    assert(atto_fs_async_create(&c.service, &broker, &c.actor, 1u) == 0);

    /* Hold one submit inside its first allocation, after the free-slot check.
     * Competing submits must not allocate, even with a still-empty queue. */
    pthread_mutex_lock(&gate);
    pause_next = 1;
    pthread_mutex_unlock(&gate);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, submit_thread, &c) == 0);
    pthread_mutex_lock(&gate);
    while (!entered) pthread_cond_wait(&changed, &gate);
    pthread_mutex_unlock(&gate);
    const int before = atomic_load(&calls);
    assert(before == 1);
    for (unsigned i = 0; i < 256u; ++i) {
        uint64_t rejected = 99u;
        assert(atto_fs_async_submit_read(c.service, &c.actor, "data/input",
                                         ATTO_FS_MAX_BYTES, &rejected) == -EAGAIN);
        assert(rejected == 0u && atomic_load(&calls) == before);
    }
    pthread_mutex_lock(&gate);
    resume = 1;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&gate);
    assert(pthread_join(thread, NULL) == 0);
    /* The worker may briefly contend with the final trylock. */
    if (c.rc == -EAGAIN) assert(submit_retry(&c) == 0);
    else assert(c.rc == 0 && c.ticket != 0u);
    settle(&c);

    /* Allocation failure must release the staging gate and leave no ticket. */
    atomic_store(&fail_next, 1);
    assert(submit_retry(&c) == -ENOMEM && c.ticket == 0u);
    assert(submit_retry(&c) == 0);
    settle(&c);
    atto_fs_async_destroy(c.service);
    puts("ATTO_FS_ASYNC_STAGING_HOST_ONLY_PASS");
    return 0;
}
