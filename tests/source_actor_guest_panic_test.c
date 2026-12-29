/* A compiled .atto actor panics (checked arithmetic). Only that actor may
 * fail: siblings of the same type keep running, the supervisor gets one PANIC
 * per failed actor, and no actor-owned temporary survives the failed turn.
 *
 * usage: test OWNED GOOD EXPECTED POISON...   (one actor per POISON) */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/SourceActorBootstrap.h"
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "ATTO_ACTOR_GUEST_PANIC_FAIL line=%d expr=%s\n", __LINE__, #c); \
    exit(1); } } while (0)
enum { MAX_POISON = 6 };

extern void oreslang_actor_Fragile_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_Fragile_on_message(OresActorI64Heap*, uint64_t, uint64_t, int64_t);

static unsigned owned;

/* Runs the compiled handler, then fills every slot reserved for temporaries.
 * The heap rejects this (abort) if the handler left one of them alive. */
static int64_t receive(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch, int64_t message) {
    const int64_t result = oreslang_actor_Fragile_on_message(heap, domain, epoch, message);
    const OresActorTurn turn = {domain, epoch};
    OresActorSlot slots[8];
    for (unsigned i = 0; i < owned; ++i) slots[i] = ores_actor_i64_heap_new(heap, turn, 0);
    for (unsigned i = owned; i-- > 0;) ores_actor_i64_heap_drop(heap, turn, slots[i]);
    return result;
}

static OresSourceActorMessageReceipt settle(void* actor, uint64_t processed, int sealed) {
    OresSourceActorMessageReceipt receipt = {0};
    for (int i = 0; i < 10000; ++i) {
        CHECK(oreslang_source_actor_message_receipt(actor, &receipt));
        if (receipt.processed_callbacks == processed && receipt.stop_requested == sealed) return receipt;
        nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    CHECK(!"actor did not settle");
    return receipt;
}

static void expect_good(void* actor, uint64_t processed, int64_t expected) {
    const OresSourceActorMessageReceipt r = settle(actor, processed, 0);
    CHECK(r.successful_messages == processed && r.failed_messages == 0 && r.failure_code == 0);
    if (processed == 1) CHECK(r.last_success_result == expected);
}

int main(int argc, char** argv) {
    CHECK(argc >= 5 && argc - 4 <= MAX_POISON);
    owned = (unsigned)strtoul(argv[1], NULL, 10);
    CHECK(owned <= 8);
    const int64_t good = strtoll(argv[2], NULL, 10), expected = strtoll(argv[3], NULL, 10);
    const int poisons = argc - 4;
    void* fragile[MAX_POISON];
    void* sibling = oreslang_source_actor_spawn(oreslang_actor_Fragile_init, receive, 1 + owned);
    CHECK(sibling);
    for (int i = 0; i < poisons; ++i) {
        fragile[i] = oreslang_source_actor_spawn(oreslang_actor_Fragile_init, receive, 1 + owned);
        CHECK(fragile[i]);
        CHECK(oreslang_source_actor_try_send(fragile[i], good));
        expect_good(fragile[i], 1, expected);
    }
    for (int i = 0; i < poisons; ++i) {
        CHECK(oreslang_source_actor_try_send(fragile[i], strtoll(argv[4 + i], NULL, 10)));
        const OresSourceActorMessageReceipt r = settle(fragile[i], 2, 1);
        CHECK(r.successful_messages == 1 && r.failed_messages == 1);
        CHECK(r.last_success_result == expected);
        CHECK(r.failure_code == ORES_SOURCE_ACTOR_FAILURE_PANIC);
        CHECK(!oreslang_source_actor_try_send(fragile[i], good));
    }
    /* The sibling is first used after every panic. */
    CHECK(oreslang_source_actor_try_send(sibling, good));
    expect_good(sibling, 1, expected);
    for (int i = 0; i < poisons; ++i) oreslang_source_actor_join_done(fragile[i]);
    oreslang_source_actor_stop(sibling);
    CHECK(oreslang_source_actor_test_panic_notices() == (uint64_t)poisons);
    CHECK(oreslang_source_actor_test_stopped_notices() == 1);
    CHECK(oreslang_source_actor_test_last_panic_code() == ORES_SOURCE_ACTOR_FAILURE_PANIC);
    printf("ATTO_ACTOR_GUEST_PANIC_PASS panicked=%d sibling=%" PRId64 "\n", poisons, expected);
    return 0;
}
