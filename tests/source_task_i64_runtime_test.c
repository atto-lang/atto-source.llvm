#include "oreslang/runtime/SourceTaskRuntime.h"
#include "oreslang/runtime/NativeActorScheduler.h"

#include <assert.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>

static _Atomic(uintptr_t) published_task = 0;
static _Atomic(int) carrier_await_status = -1;
static _Atomic(int) tasklocal_producer_ready = 0;
static _Atomic(int) tasklocal_producer_release = 0;

/* Bounded guest-carrier observation: the producer must run before await. */
static pthread_mutex_t eager_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t eager_cond = PTHREAD_COND_INITIALIZER;
static int eager_started = 0;
static int64_t eager_producer(void) {
    assert(pthread_mutex_lock(&eager_mutex) == 0);
    eager_started = 1;
    assert(pthread_cond_signal(&eager_cond) == 0);
    assert(pthread_mutex_unlock(&eager_mutex) == 0);
    return 42;
}


typedef struct {
    void* task;
    _Atomic(int)* go;
    int status;
} DuplicateAwaitContext;

static int64_t simple_producer(void) {
    int64_t missing = -1;
    assert(!oreslang_source_task_local_i64_get_checked(&missing));
    assert(missing == -1);
    assert(!oreslang_source_task_local_i64_get_slot_checked(7u, &missing));
    assert(missing == -1);
    return 7;
}

static int64_t tasklocal_producer(void) {
    int64_t missing = -1;
    assert(!oreslang_source_task_local_i64_get_checked(&missing));
    assert(oreslang_source_task_local_i64_set_checked(41));
    assert(oreslang_source_task_local_i64_set_slot_checked(1u, -9));
    assert(oreslang_source_task_local_i64_set_slot_checked(7u, 99));
    assert(!oreslang_source_task_local_i64_set_slot_checked(
        ORES_SOURCE_TASK_LOCAL_I64_SLOTS, 123));
    int64_t keyed = 0;
    assert(oreslang_source_task_local_i64_get_slot_checked(1u, &keyed));
    assert(keyed == -9);
    assert(oreslang_source_task_local_i64_clear_slot_checked(1u));
    assert(!oreslang_source_task_local_i64_clear_slot_checked(1u));
    assert(!oreslang_source_task_local_i64_get_slot_checked(1u, &keyed));
    assert(!oreslang_source_task_local_i64_get_slot_checked(
        ORES_SOURCE_TASK_LOCAL_I64_SLOTS, &keyed));
    assert(!oreslang_source_task_local_i64_clear_slot_checked(
        ORES_SOURCE_TASK_LOCAL_I64_SLOTS));
    assert(oreslang_source_task_local_i64_get_slot_checked(7u, &keyed));
    assert(keyed == 99);

    // Compiler-issued i64 descriptors are separate from raw host slots.
    // Once a slot binds to a key, the type/key tag cannot be changed even
    // after a clear; missing, wrong-kind and foreign key reads fail closed.
    const uint64_t key_a =
        ORES_SOURCE_TASK_LOCAL_I64_TAG_PREFIX | UINT64_C(0x1234);
    const uint64_t key_b =
        ORES_SOURCE_TASK_LOCAL_I64_TAG_PREFIX | UINT64_C(0x5678);
    assert(!oreslang_source_task_local_i64_get_keyed_checked(
        2u, key_a, &keyed));
    assert(!oreslang_source_task_local_i64_set_keyed_checked(
        2u, UINT64_C(0x1234), 44));
    assert(!oreslang_source_task_local_i64_set_keyed_checked(
        2u, ORES_SOURCE_TASK_LOCAL_I64_TAG_PREFIX, 44));
    assert(!oreslang_source_task_local_i64_set_keyed_checked(
        ORES_SOURCE_TASK_LOCAL_I64_SLOTS, key_a, 44));
    assert(oreslang_source_task_local_i64_set_keyed_checked(2u, key_a, -44));
    assert(oreslang_source_task_local_i64_set_keyed_checked(3u, key_b, 123));
    assert(!oreslang_source_task_local_i64_set_slot_checked(2u, 11));
    assert(!oreslang_source_task_local_i64_get_slot_checked(2u, &keyed));
    assert(!oreslang_source_task_local_i64_clear_slot_checked(2u));
    assert(!oreslang_source_task_local_i64_set_keyed_checked(2u, key_b, 44));
    assert(!oreslang_source_task_local_i64_get_keyed_checked(
        2u, key_b, &keyed));
    assert(oreslang_source_task_local_i64_get_keyed_checked(
        2u, key_a, &keyed));
    assert(keyed == -44);
    assert(oreslang_source_task_local_i64_get_keyed_checked(
        3u, key_b, &keyed));
    assert(keyed == 123);
    assert(!oreslang_source_task_local_i64_clear_keyed_checked(2u, key_b));
    assert(oreslang_source_task_local_i64_clear_keyed_checked(2u, key_a));
    assert(!oreslang_source_task_local_i64_clear_keyed_checked(2u, key_a));
    assert(!oreslang_source_task_local_i64_set_keyed_checked(2u, key_b, 12));
    assert(oreslang_source_task_local_i64_set_keyed_checked(2u, key_a, 12));
    assert(oreslang_source_task_local_i64_get_keyed_checked(
        2u, key_a, &keyed));
    assert(keyed == 12);
    // Keep a real scheduler turn active while a foreign pthread attempts to
    // spoof the TaskLocal accessor with an otherwise valid native symbol.
    atomic_store_explicit(
        &tasklocal_producer_ready, 1, memory_order_release);
    while (!atomic_load_explicit(
               &tasklocal_producer_release, memory_order_acquire))
        sched_yield();
    int64_t value = 0;
    assert(oreslang_source_task_local_i64_get_checked(&value));
    assert(value == 41);
    // The compiler's checked guest intrinsics are identical to these wrappers.
    oreslang_source_task_local_i64_set(42);
    return oreslang_source_task_local_i64_get();
}

static void* duplicate_await(void* opaque) {
    DuplicateAwaitContext* context = (DuplicateAwaitContext*)opaque;
    while (!atomic_load_explicit(context->go, memory_order_acquire))
        sched_yield();
    int64_t ignored = 0;
    context->status = oreslang_source_task_await_i64_checked(
        context->task, &ignored);
    return NULL;
}

static int64_t producer(void) {
    uintptr_t raw = 0;
    while ((raw = atomic_load_explicit(
                &published_task, memory_order_acquire)) == 0)
        sched_yield();

    int64_t impossible = 0;
    const int status = oreslang_source_task_await_i64_checked(
        (void*)raw, &impossible);
    atomic_store_explicit(
        &carrier_await_status, status, memory_order_release);
    return 41;
}

typedef struct {
    OresNativeActorScheduler* scheduler;
    OresNativeActorRef actor;
    void* external_task;
    _Atomic int invoked;
    _Atomic int status;
    _Atomic int await_status;
    _Atomic int shutdown_status;
} ActorPoolFallbackProbe;

static pthread_mutex_t foreign_probe_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t foreign_probe_cond = PTHREAD_COND_INITIALIZER;
static int foreign_probe_finished = 0;

static int64_t producer_after_foreign_probe(void) {
    struct timespec deadline;
    assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC);
    deadline.tv_sec += 10;
    assert(pthread_mutex_lock(&foreign_probe_mutex) == 0);
    while (!foreign_probe_finished)
        assert(pthread_cond_timedwait(
            &foreign_probe_cond, &foreign_probe_mutex, &deadline) == 0);
    assert(pthread_mutex_unlock(&foreign_probe_mutex) == 0);
    return 7;
}

static void attempt_actor_task_on_native_carrier(
        void* raw, size_t actor_index, uint64_t payload) {
    ActorPoolFallbackProbe* probe = (ActorPoolFallbackProbe*)raw;
    assert(actor_index == 0 && (payload == 1 || payload == 2));
    assert(ores_native_actor_scheduler_in_any_actor_turn());
    assert(ores_native_actor_scheduler_is_current_actor(
        probe->scheduler, probe->actor));
    if (payload == 2) {
        /* The host has already consumed the foreign Task. Even when
         * teardown would otherwise succeed, a carrier must not perform it. */
        atomic_store_explicit(&probe->shutdown_status,
            oreslang_source_task_runtime_shutdown(), memory_order_release);
        return;
    }

    /* The scalar legacy ABI must not create its separate synthetic actor
     * scheduler when called from a genuine actor's admitted turn. */
    void* task = (void*)1;
    int status = oreslang_source_task_start_i64_checked(
        simple_producer, &task);
    assert(task == NULL);
    atomic_store_explicit(&probe->status, status, memory_order_release);

    // The foreign task is valid, but this carrier cannot use the
    // synchronous host wait or consume the task's result.
    int64_t untouched = -1;
    status = oreslang_source_task_await_i64_checked(probe->external_task, &untouched);
    assert(untouched == -1);
    atomic_store_explicit(&probe->await_status, status, memory_order_release);
    assert(pthread_mutex_lock(&foreign_probe_mutex) == 0);
    foreign_probe_finished = 1;
    assert(pthread_cond_signal(&foreign_probe_cond) == 0);
    assert(pthread_mutex_unlock(&foreign_probe_mutex) == 0);
    atomic_store_explicit(&probe->invoked, 1, memory_order_release);
}

int main(void) {
    void* task = 0;
    assert(oreslang_source_task_start_i64_checked(producer, &task)
        == ORES_SOURCE_TASK_OK);
    assert(task != 0);
    atomic_store_explicit(
        &published_task, (uintptr_t)task, memory_order_release);

    int64_t result = 0;
    assert(oreslang_source_task_await_i64_checked(task, &result)
        == ORES_SOURCE_TASK_OK);
    assert(result == 41);
    assert(atomic_load_explicit(
        &carrier_await_status, memory_order_acquire)
        == ORES_SOURCE_TASK_WOULD_DEADLOCK);

    int64_t duplicate = 0;
    assert(oreslang_source_task_await_i64_checked(task, &duplicate)
        == ORES_SOURCE_TASK_ALREADY_CONSUMED);

    assert(oreslang_source_task_runtime_shutdown() == 1);
    assert(oreslang_source_task_runtime_shutdown() == 1);

    // No host thread may access the retired TaskLocal slot, even when it
    // retains the typed function symbol. Next task begins with no value.
    int64_t forbidden = -1;
    assert(!oreslang_source_task_local_i64_set_checked(4));
    assert(!oreslang_source_task_local_i64_get_checked(&forbidden));
    assert(!oreslang_source_task_local_i64_get_checked(NULL));
    void* owned = NULL;
    assert(oreslang_source_task_start_i64_checked(tasklocal_producer, &owned)
        == ORES_SOURCE_TASK_OK);
    while (!atomic_load_explicit(
               &tasklocal_producer_ready, memory_order_acquire))
        sched_yield();
    // A premature external shutdown MUST fail without closing the active
    // producer: its next authenticated TaskLocal read/write must still work.
    // Before the fix shutdown set runtime.closing=1 while awaiting the task,
    // so the producer's checked TaskLocal calls failed or aborted.
    assert(oreslang_source_task_runtime_shutdown() == 0);
    assert(oreslang_source_task_runtime_shutdown() == 0);
    void* rejected_concurrent = NULL;
    assert(oreslang_source_task_start_i64_checked(
        simple_producer, &rejected_concurrent)
        == ORES_SOURCE_TASK_RESOURCE_EXHAUSTED);
    assert(rejected_concurrent == NULL);
    // Reject foreign access WHILE the right Task is actively running.
    assert(!oreslang_source_task_local_i64_set_checked(99));
    assert(!oreslang_source_task_local_i64_get_checked(&forbidden));
    assert(!oreslang_source_task_local_i64_set_slot_checked(7u, 100));
    assert(!oreslang_source_task_local_i64_get_slot_checked(7u, &forbidden));
    assert(!oreslang_source_task_local_i64_clear_slot_checked(7u));
    const uint64_t foreign_key =
        ORES_SOURCE_TASK_LOCAL_I64_TAG_PREFIX | UINT64_C(0x1234);
    assert(!oreslang_source_task_local_i64_set_keyed_checked(
        2u, foreign_key, 7));
    assert(!oreslang_source_task_local_i64_get_keyed_checked(
        2u, foreign_key, &forbidden));
    assert(!oreslang_source_task_local_i64_clear_keyed_checked(
        2u, foreign_key));
    atomic_store_explicit(
        &tasklocal_producer_release, 1, memory_order_release);
    int64_t owned_result = 0;
    assert(oreslang_source_task_await_i64_checked(owned, &owned_result)
        == ORES_SOURCE_TASK_OK);
    assert(owned_result == 42);
    assert(!oreslang_source_task_local_i64_set_checked(42));
    assert(!oreslang_source_task_local_i64_get_checked(&forbidden));
    assert(oreslang_source_task_runtime_shutdown() == 1);

    /*
     * Submit without immediately awaiting. A lazily scheduled Task deadlocks
     * this bounded condition-variable wait: no call to await can wake the
     * producer. Do not use sleep duration as the concurrency assertion.
     */
    void* eager_task = NULL;
    assert(oreslang_source_task_start_i64_checked(
        eager_producer, &eager_task) == ORES_SOURCE_TASK_OK);
    assert(eager_task != NULL);
    void* rejected_second = (void*)1;
    assert(oreslang_source_task_start_i64_checked(
        simple_producer, &rejected_second)
        == ORES_SOURCE_TASK_RESOURCE_EXHAUSTED);
    assert(rejected_second == NULL);

    struct timespec deadline;
    assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC);
    deadline.tv_sec += 15;
    assert(pthread_mutex_lock(&eager_mutex) == 0);
    while (!eager_started) {
        const int waiting = pthread_cond_timedwait(
            &eager_cond, &eager_mutex, &deadline);
        assert(waiting == 0);
    }
    assert(pthread_mutex_unlock(&eager_mutex) == 0);
    int64_t eager_result = 0;
    assert(oreslang_source_task_await_i64_checked(
        eager_task, &eager_result) == ORES_SOURCE_TASK_OK);
    assert(eager_result == 42);
    assert(oreslang_source_task_runtime_shutdown() == 1);

    /*
     * Race duplicate post-consumption await admission against physical
     * shutdown/reclamation. The duplicate may enter before the closing fence
     * (ALREADY_CONSUMED) or after it (INVALID), but it must never touch freed
     * task synchronization state.
     */
    for (int i = 0; i < 64; ++i) {
        void* raced_task = NULL;
        assert(oreslang_source_task_start_i64_checked(
            simple_producer, &raced_task) == ORES_SOURCE_TASK_OK);
        int64_t raced_result = 0;
        assert(oreslang_source_task_await_i64_checked(
            raced_task, &raced_result) == ORES_SOURCE_TASK_OK);
        assert(raced_result == 7);

        _Atomic(int) go = 0;
        DuplicateAwaitContext context = {
            .task = raced_task,
            .go = &go,
            .status = -1
        };
        pthread_t duplicate;
        assert(pthread_create(
            &duplicate, NULL, duplicate_await, &context) == 0);
        atomic_store_explicit(&go, 1, memory_order_release);

        assert(oreslang_source_task_runtime_shutdown() == 1);
        assert(pthread_join(duplicate, NULL) == 0);
        assert(context.status == ORES_SOURCE_TASK_ALREADY_CONSUMED ||
            context.status == ORES_SOURCE_TASK_INVALID);
    }

    assert(oreslang_source_task_runtime_shutdown() == 1);

    /* A native actor callback is not permitted to escape to the singleton
     * legacy Task<int> worker pool. Outside the callback, no actor carrier
     * identity may leak onto this host thread. */
    assert(!ores_native_actor_scheduler_in_any_actor_turn());
    ActorPoolFallbackProbe probe = {0};
    assert(oreslang_source_task_start_i64_checked(
        producer_after_foreign_probe, &probe.external_task)
        == ORES_SOURCE_TASK_OK);
    OresNativeActorScheduler* actor_scheduler =
        ores_native_actor_scheduler_open(
            1, 4, 1, attempt_actor_task_on_native_carrier, &probe);
    assert(actor_scheduler != NULL);
    probe.scheduler = actor_scheduler;
    probe.actor = ores_native_actor_scheduler_spawn(actor_scheduler, 0);
    assert(probe.actor.scheduler_domain != 0);
    assert(ores_native_actor_scheduler_try_send(
        actor_scheduler, probe.actor, 1) == ORES_NATIVE_SEND_ACCEPTED);
    assert(ores_native_actor_scheduler_drain(actor_scheduler));
    assert(atomic_load_explicit(&probe.invoked, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&probe.status, memory_order_acquire)
        == ORES_SOURCE_TASK_ACTOR_POOL_UNSUPPORTED);
    assert(atomic_load_explicit(&probe.await_status, memory_order_acquire)
        == ORES_SOURCE_TASK_CARRIER_WAIT_UNSUPPORTED);
    int64_t external_result = 0;
    assert(oreslang_source_task_await_i64_checked(probe.external_task, &external_result)
        == ORES_SOURCE_TASK_OK);
    assert(external_result == 7);
    atomic_store_explicit(&probe.shutdown_status, -1, memory_order_release);
    assert(ores_native_actor_scheduler_try_send(
        actor_scheduler, probe.actor, 2) == ORES_NATIVE_SEND_ACCEPTED);
    assert(ores_native_actor_scheduler_drain(actor_scheduler));
    assert(atomic_load_explicit(&probe.shutdown_status, memory_order_acquire) == 0);
    assert(ores_native_actor_scheduler_stop(actor_scheduler, probe.actor));
    ores_native_actor_scheduler_retire(actor_scheduler);
    assert(ores_native_actor_scheduler_try_destroy(actor_scheduler));
    assert(!ores_native_actor_scheduler_in_any_actor_turn());
    assert(oreslang_source_task_runtime_shutdown() == 1);
    return 0;
}
