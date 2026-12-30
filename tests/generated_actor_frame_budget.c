/* Linux host driver for the compiler-generated frame-budget handlers.
 * Sequence by receipts so that STOP cannot abandon the test messages. */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/SourceActorBootstrap.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "frame budget failed at %d: %s\n", __LINE__, #x); \
    abort(); } } while (0)

extern void oreslang_actor_EmptyBudget_init(OresActorI64Heap*, uint64_t, uint64_t);
extern void oreslang_actor_OneTurn_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_EmptyBudget_on_message(
    OresActorI64Heap*, uint64_t, uint64_t, int64_t);
extern int64_t oreslang_actor_OneTurn_on_message(
    OresActorI64Heap*, uint64_t, uint64_t, int64_t);

static void deliver(OresSourceActorId id, int64_t value, int failed,
                    uint64_t successes, int64_t last) {
    CHECK(oreslang_source_actor_try_send_id(id, value));
    OresSourceActorMessageReceipt r = {0};
    for (int i = 0; i < 5000; ++i) {
        CHECK(oreslang_source_actor_message_receipt_id(id, &r));
        if (r.processed_callbacks == successes + (uint64_t)failed &&
            (!failed || r.stop_requested)) break;
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    CHECK(r.processed_callbacks == successes + (uint64_t)failed);
    CHECK(r.failed_messages == (uint64_t)failed && r.successful_messages == successes);
    CHECK(r.last_success_result == last && r.stop_requested == failed);
    CHECK(r.failure_code == (failed ? ORES_SOURCE_ACTOR_FAILURE_FRAME : 0));
    if (failed) {
        CHECK(oreslang_source_actor_send_status_id(id, 99) == ORES_NATIVE_SEND_TERMINATED);
        oreslang_source_actor_join_done_id(id);
        CHECK(oreslang_source_actor_send_status_id(id, 99) == ORES_NATIVE_SEND_INVALID_REF);
    }
}

static OresSourceActorId one_turn(void) {
    return oreslang_source_actor_spawn_id(oreslang_actor_OneTurn_init,
        oreslang_actor_OneTurn_on_message, 1);
}

int __wrap_main(void) {
    OresSourceActorId peer = one_turn();
    OresSourceActorId empty = oreslang_source_actor_spawn_id(
        oreslang_actor_EmptyBudget_init, oreslang_actor_EmptyBudget_on_message, 1);
    OresSourceActorId limited = one_turn();
    CHECK(peer && empty && limited && peer != limited);
    deliver(empty, 7, 1, 0, 0);
    deliver(limited, 9, 0, 1, 9);
    deliver(limited, 8, 1, 1, 9);
    /* Joining the child settles its own turns. The root's CONTROL
     * callback runs independently while the healthy peer is alive. */
    for (int i = 0; i < 5000 && oreslang_source_actor_test_terminal_notices() < 2; ++i) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    CHECK(oreslang_source_actor_test_terminal_notices() == 2);
    CHECK(oreslang_source_actor_test_panic_notices() == 2);
    CHECK(oreslang_source_actor_test_last_panic_code() == ORES_SOURCE_ACTOR_FAILURE_FRAME);
    deliver(peer, 42, 0, 1, 42);
    oreslang_source_actor_stop_id(peer);
    CHECK(oreslang_source_actor_test_terminal_notices() == 3);
    CHECK(oreslang_source_actor_test_panic_notices() == 2);
    CHECK(oreslang_source_actor_test_stopped_notices() == 1);
    puts("GENERATED_FRAME_BUDGET_PASS panics=2 peer=42");
    return 0;
}
