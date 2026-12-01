#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/SourceActorBootstrap.h"

#include <assert.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>

int compiled_source_main(void);
void oreslang_actor_Worker_init(OresActorI64Heap*, uint64_t, uint64_t);
int oreslang_actor_Worker_task_body(int64_t*);
int64_t oreslang_actor_Worker_task_resume(int64_t);
void oreslang_actor_Overflow_init(OresActorI64Heap*, uint64_t, uint64_t);
int oreslang_actor_Overflow_task_body(int64_t*);
int64_t oreslang_actor_Overflow_task_resume(int64_t);

static atomic_int slow_task_entered, let_task_retire, slow_resume_calls;

static int delayed_body(int64_t* result) {
    assert(atomic_fetch_add(&slow_task_entered, 1) == 0);
    while (!atomic_load(&let_task_retire)) sched_yield();
    return oreslang_actor_Worker_task_body(result);
}

static int64_t delayed_resume(int64_t result) {
    atomic_fetch_add(&slow_resume_calls, 1);
    return oreslang_actor_Worker_task_resume(result);
}

static time_t start;

static void poll(void) {
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    assert(now.tv_sec - start < 10);
    sched_yield();
}

static OresSourceActorMessageReceipt receipt(OresSourceActorId actor) {
    OresSourceActorMessageReceipt result;
    assert(oreslang_source_actor_message_receipt_id(actor, &result));
    return result;
}

int main(void) {
    /* Exercise the actual compiler-driven spawn/send/stop entry as well. */
    assert(compiled_source_main() == 42);

    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    start = now.tv_sec;
    const OresSourceActorId slow = oreslang_source_actor_spawn_task_id(
        oreslang_actor_Worker_init, delayed_body, delayed_resume, 1);
    const OresSourceActorId fast = oreslang_source_actor_spawn_task_id(
        oreslang_actor_Worker_init, oreslang_actor_Worker_task_body,
        oreslang_actor_Worker_task_resume, 1);
    const OresSourceActorId overflow = oreslang_source_actor_spawn_task_id(
        oreslang_actor_Overflow_init, oreslang_actor_Overflow_task_body,
        oreslang_actor_Overflow_task_resume, 1);
    assert(oreslang_source_actor_try_send_id(slow, 1));
    while (!atomic_load(&slow_task_entered)) poll();
    assert(oreslang_source_actor_try_send_id(slow, 2));
    assert(oreslang_source_actor_try_send_id(fast, 3));
    assert(oreslang_source_actor_try_send_id(fast, 4));
    assert(oreslang_source_actor_try_send_id(overflow, 5));
    while (receipt(fast).processed_callbacks < 2 || !receipt(overflow).stop_requested) poll();
    const OresSourceActorMessageReceipt completed = receipt(fast);
    assert(completed.successful_messages == 2 && completed.last_success_result == 42);
    assert(!completed.failed_messages);
    const OresSourceActorMessageReceipt failure = receipt(overflow);
    assert(failure.processed_callbacks == 1 && failure.failed_messages == 1);
    assert(!failure.successful_messages && failure.failure_code == ORES_SOURCE_ACTOR_FAILURE_TASK);
    assert(!receipt(slow).processed_callbacks);
    assert(atomic_load(&slow_resume_calls) == 0);

    assert(oreslang_source_actor_try_request_stop_id(slow));
    atomic_store(&let_task_retire, 1);
    oreslang_source_actor_join_done_id(slow);
    assert(atomic_load(&slow_resume_calls) == 0);
    oreslang_source_actor_join_done_id(overflow);
    while (!oreslang_source_actor_test_panic_notices()) poll();
    assert(oreslang_source_actor_test_panic_notices() == 1);
    assert(oreslang_source_actor_test_last_panic_code() == ORES_SOURCE_ACTOR_FAILURE_TASK);
    oreslang_source_actor_stop_id(fast);
    assert(!oreslang_source_actor_message_receipt_id(slow, &(OresSourceActorMessageReceipt){0}));
    puts("compiled actor TASK/WAKE verified");
    return 0;
}
