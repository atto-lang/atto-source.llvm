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
    assert(!"unexpected broker write");
    return -EIO;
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
int main(void) {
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
