#include "oreslang/runtime/FreestandingActorKernel.h"
#include <assert.h>
#include <stdio.h>

/* Host-only finite refinement of the cooperative scheduler.  A runnable
 * target must be selected within N ticks if no spawn/reset changes the
 * cursor and every handler returns.  This is not a wall-clock bound. */
static int echo(uint64_t fields[ORES_KERNEL_FIELDS], int64_t payload,
                int64_t *result) {
    (void)fields;
    *result = payload;
    return 1;
}

static int fail(uint64_t fields[ORES_KERNEL_FIELDS], int64_t payload,
                int64_t *result) {
    (void)fields;
    (void)payload;
    (void)result;
    return 0;
}

static uint32_t distance(uint32_t cursor, uint32_t slot) {
    return (slot + ORES_KERNEL_ACTORS - cursor) % ORES_KERNEL_ACTORS;
}

int main(void) {
    uint32_t cases = 0;
    /* Every event-ready mask, cursor, and continuously runnable target.
     * Non-target ready slots exercise delivery, retirement, and fault paths.
     * Non-ready slots alternate between inactive and active-but-idle. */
    for (uint32_t cursor = 0; cursor < ORES_KERNEL_ACTORS; ++cursor) {
        for (uint32_t target = 0; target < ORES_KERNEL_ACTORS; ++target) {
            for (uint32_t mask = 0; mask < (1u << ORES_KERNEL_ACTORS); ++mask) {
                if (!(mask & (1u << target))) continue;
                for (uint32_t variant = 0; variant < 4; ++variant) {
                    OresKernel vm = {0};
                    assert(ores_kernel_init(&vm) == ORES_KERNEL_OK);
                    for (uint32_t slot = 0; slot < ORES_KERNEL_ACTORS; ++slot) {
                        OresKernelRef ref;
                        assert(ores_kernel_spawn(&vm, echo, &ref) == ORES_KERNEL_OK);
                        assert(ref.slot == slot);
                        if (mask & (1u << slot)) {
                            if (slot == target || variant == 0) {
                                assert(ores_kernel_send(&vm, ref, slot + 1) == ORES_KERNEL_OK);
                            } else if (variant == 1) {
                                assert(ores_kernel_stop(&vm, ref) == ORES_KERNEL_OK);
                            } else if (variant == 2) {
                                vm.actors[slot].head = ORES_KERNEL_MAILBOX;
                            } else {
                                vm.actors[slot].handler = fail;
                                assert(ores_kernel_send(&vm, ref, slot + 1) == ORES_KERNEL_OK);
                            }
                        } else if (slot % 2 == 0) {
                            vm.actors[slot].active = 0;
                            vm.actors[slot].handler = 0;
                        }
                    }
                    vm.next_slot = cursor;
                    /* Independent rank oracle: choose the event-ready slot
                     * with minimum circular distance, not a scheduler scan. */
                    uint32_t chosen = target;
                    for (uint32_t slot = 0; slot < ORES_KERNEL_ACTORS; ++slot) {
                        if ((mask & (1u << slot)) &&
                            distance(cursor, slot) < distance(cursor, chosen)) {
                            chosen = slot;
                        }
                    }
                    const OresKernelTick expected = chosen == target || variant == 0
                        ? ORES_KERNEL_DELIVERED : variant == 1
                        ? ORES_KERNEL_RETIRED : ORES_KERNEL_HANDLER_FAILED;
                    assert(ores_kernel_tick(&vm) == expected);
                    assert(vm.executing == 0);
                    assert(vm.next_slot == (chosen + 1) % ORES_KERNEL_ACTORS);
                    if (chosen == target) {
                        assert(vm.actors[target].processed == 1);
                        assert(vm.actors[target].last_result == (int64_t)target + 1);
                    } else {
                        assert(vm.actors[target].processed == 0);
                        assert(vm.actors[target].length == 1);
                        /* Strictly decreasing natural-number rank proves
                         * termination even if other ready masks change. */
                        assert(distance(vm.next_slot, target) < distance(cursor, target));
                    }
                    ++cases;
                }
            }
        }
    }
    assert(cases == ORES_KERNEL_ACTORS * ORES_KERNEL_ACTORS *
                    (1u << (ORES_KERNEL_ACTORS - 1)) * 4u);
    printf("FREESTANDING_SCHEDULER_RANK_PASS %u cases\n", cases);
    return 0;
}
