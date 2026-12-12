/* Direct host-runtime closure regression; the guest FIFO suite is separate.
 * Hold the first handler, race a sender with global finish, and require
 * exactly the admitted prefix to drain before join and retirement. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include "../runtime/actor_send_result_v1.h"

extern int32_t atto_actor_spawn(int32_t);
extern void atto_actor_finish(void);
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int entered, released;
static unsigned processed;
static int64_t observed[129];

void atto_actor_init(int32_t kind) { assert(kind == 0); }
void atto_actor_receive(int32_t kind, int64_t value, int64_t sequence) {
    assert(kind == 0);
    assert(pthread_mutex_lock(&lock) == 0);
    if (sequence == 0) {
        entered = 1;
        assert(pthread_cond_broadcast(&changed) == 0);
        while (!released) assert(pthread_cond_wait(&changed, &lock) == 0);
    }
    assert(processed < 129 && sequence == (int64_t)processed);
    observed[processed++] = value;
    assert(pthread_mutex_unlock(&lock) == 0);
}
static void *close_runtime(void *arg) {
    (void)arg;
    atto_actor_finish();
    return NULL;
}
int main(void) {
    int32_t actor = atto_actor_spawn(0);
    assert(actor != 0);
    AttoActorSendResultV1 initial = atto_actor_send_result_v1(actor, 0);
    assert(initial.tag == ATTO_SEND_ADMITTED_V1 && initial.reason == ATTO_SEND_ERROR_NONE_V1);
    assert(pthread_mutex_lock(&lock) == 0);
    while (!entered) assert(pthread_cond_wait(&changed, &lock) == 0);
    assert(pthread_mutex_unlock(&lock) == 0);
    pthread_t closer;
    assert(pthread_create(&closer, NULL, close_runtime, NULL) == 0);
    unsigned admitted = 1;
    for (;;) {
        AttoActorSendResultV1 r = atto_actor_send_result_v1(actor, admitted);
        if (r.tag == ATTO_SEND_ADMITTED_V1) {
            assert(r.reason == ATTO_SEND_ERROR_NONE_V1 && admitted < 129);
            ++admitted;
        } else {
            assert(r.tag == ATTO_SEND_REJECTED_V1);
            if (r.reason == ATTO_SEND_ERROR_UNAVAILABLE_V1) break;
            assert(r.reason == ATTO_SEND_ERROR_FULL_V1);
            sched_yield();
        }
    }
    for (unsigned i = 0; i < 32; ++i) {
        AttoActorSendResultV1 r = atto_actor_send_result_v1(actor, 999);
        assert(r.tag == ATTO_SEND_REJECTED_V1 && r.reason == ATTO_SEND_ERROR_UNAVAILABLE_V1);
    }
    assert(pthread_mutex_lock(&lock) == 0);
    assert(processed == 0);
    released = 1;
    assert(pthread_cond_broadcast(&changed) == 0);
    assert(pthread_mutex_unlock(&lock) == 0);
    assert(pthread_join(closer, NULL) == 0);
    assert(processed == admitted);
    for (unsigned i = 0; i < admitted; ++i) assert(observed[i] == (int64_t)i);
    assert(atto_actor_spawn(0) == 0);
    AttoActorSendResultV1 after = atto_actor_send_result_v1(actor, 1000);
    assert(after.tag == ATTO_SEND_REJECTED_V1 && after.reason == ATTO_SEND_ERROR_UNAVAILABLE_V1);
    assert(pthread_cond_destroy(&changed) == 0);
    assert(pthread_mutex_destroy(&lock) == 0);
    printf("ACTOR_CLOSE_RACE_PASS admitted=%u processed=%u\n", admitted, processed);
    return 0;
}
