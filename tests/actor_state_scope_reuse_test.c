#include "ActorStateScope.h"
#include <assert.h>
#include <stdio.h>

/* Actual host-only primitive: scheduler lane/authentication are premises. */
static void same(const ores_actor_state_scope *a, const ores_actor_state_scope *b) {
    assert(a->owner_actor_id == b->owner_actor_id);
    assert(a->generation == b->generation);
    assert(a->owner_continuation_id == b->owner_continuation_id);
    assert(a->depth == b->depth && a->active == b->active);
    for (uint32_t i = 0; i < ORES_ACTOR_STATE_MAX_NESTING; ++i)
        assert(a->loan_stack[i] == b->loan_stack[i]);
}
int main(void) {
    ores_actor_state_scope gate = {.owner_actor_id = 7};
    uint64_t old = 0;
    unsigned histories = 0;
    for (unsigned round = 0; round < 1024; ++round) {
        uint64_t continuation = 1 + round % 2, now = 0;
        assert(ores_actor_state_enter_continuation(&gate, 7, continuation, &now) == ORES_ACTOR_STATE_OK);
        assert(now == old + 1);
        ores_actor_state_scope saved = gate;
        assert(ores_actor_state_leave_continuation(&gate, 7, continuation, old) == ORES_ACTOR_STATE_STALE);
        assert(ores_actor_state_leave_continuation(&gate, 8, continuation, now) == ORES_ACTOR_STATE_WRONG_OWNER);
        assert(ores_actor_state_leave_continuation(&gate, 7, continuation + 2, now) == ORES_ACTOR_STATE_WRONG_OWNER);
        assert(ores_actor_state_ready_to_suspend(&gate, 7) == ORES_ACTOR_STATE_BUSY_LOAN);
        same(&gate, &saved);
        assert(ores_actor_state_check_continuation(&gate, 7, continuation, now) == ORES_ACTOR_STATE_OK);
        assert(ores_actor_state_leave_continuation(&gate, 7, continuation, now) == ORES_ACTOR_STATE_OK);
        assert(ores_actor_state_ready_to_suspend(&gate, 7) == ORES_ACTOR_STATE_OK);
        assert(ores_actor_state_leave_continuation(&gate, 7, continuation, now) == ORES_ACTOR_STATE_STALE);
        old = now;
        ++histories;
    }
    /* Last representable token; failed issue must not mutate state or output. */
    gate.generation = UINT64_MAX - 1;
    uint64_t last = 0, denied = 123;
    assert(ores_actor_state_enter_continuation(&gate, 7, 9, &last) == ORES_ACTOR_STATE_OK);
    assert(last == UINT64_MAX);
    ores_actor_state_scope saved = gate;
    assert(ores_actor_state_enter_continuation(&gate, 7, 9, &denied) == ORES_ACTOR_STATE_LIMIT);
    assert(denied == 123);
    same(&gate, &saved);
    assert(ores_actor_state_leave_continuation(&gate, 7, 9, last) == ORES_ACTOR_STATE_OK);
    saved = gate;
    assert(ores_actor_state_enter_continuation(&gate, 7, 10, &denied) == ORES_ACTOR_STATE_LIMIT);
    assert(denied == 123);
    same(&gate, &saved);
    assert(ores_actor_state_ready_to_suspend(&gate, 7) == ORES_ACTOR_STATE_OK);
    printf("ACTUAL_STATE_SCOPE_REUSE_PASS HOST_ONLY histories=%u exhaustion=PASS\n", histories);
    return 0;
}
