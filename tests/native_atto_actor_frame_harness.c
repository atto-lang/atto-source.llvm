/* Exercise the exact compiled Counter through admitted production VM turns.
 * No fake frame ABI, host-computed guest results or direct handler invocation. */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/SourceActorBootstrap.h"
#include <stdint.h>
#include <time.h>

extern void oreslang_actor_Counter_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_Counter_on_message(
    OresActorI64Heap*, uint64_t, uint64_t, int64_t);

static int check_result(OresSourceActorId actor, uint64_t count, int64_t expected) {
    const struct timespec pause = {0, 1000000};
    for (unsigned i = 0; i < 5000; ++i) {
        OresSourceActorMessageReceipt receipt = {0};
        if (!oreslang_source_actor_message_receipt_id(actor, &receipt) ||
            receipt.failed_messages || receipt.failure_code || receipt.stop_requested)
            return 0;
        if (receipt.processed_callbacks >= count)
            return receipt.processed_callbacks == count &&
                   receipt.successful_messages == count &&
                   receipt.last_success_result == expected;
        (void)nanosleep(&pause, 0);
    }
    return 0;
}

int main(void) {
    const OresSourceActorId actor = oreslang_source_actor_spawn_id(
        oreslang_actor_Counter_init, oreslang_actor_Counter_on_message, 3);
    const struct timespec pause = {0, 1000000};
    int ready = 0;
    for (unsigned i = 0; i < 5000; ++i) {
        const int status = oreslang_source_actor_ready_status_id(actor);
        if (status == ORES_SOURCE_ACTOR_STARTUP_READY) {
            ready = 1;
            break;
        }
        if (status == ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY || status < 0)
            break;
        (void)nanosleep(&pause, 0);
    }
    int result = 0;
    if (!ready) result = 11;
    else if (!oreslang_source_actor_try_send_id(actor, 3) ||
             !check_result(actor, 1, 45)) result = 14;
    else if (!oreslang_source_actor_try_send_id(actor, 2) ||
             !check_result(actor, 2, 89)) result = 16;
    /* Failure may already request STOP; always wait for physical retirement. */
    (void)oreslang_source_actor_try_request_stop_id(actor);
    oreslang_source_actor_join_done_id(actor);
    return result;
}
