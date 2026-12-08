#include "../src/main/cpp/oreslang/runtime/ActorStateScope.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

/* Raw exclusive-lane scope, not the parallel read/write actor arbiter. */
static void require(bool b) { if (!b) abort(); }
static uint64_t histories, transitions;
static void replay(const unsigned *actions, unsigned length) {
    ores_actor_state_scope s = {.owner_actor_id = 17};
    uint64_t stack[6] = {0}, generation = 0, owner = 0;
    unsigned depth = 0;
    for (unsigned k = 0; k < length; ++k) {
        unsigned a = actions[k];
        if (a < 3) {
            uint64_t token = UINT64_MAX, who = a == 1 ? 102 : 101;
            uint64_t actor = a == 2 ? 18 : 17;
            ores_actor_state_result expected = actor != 17 ? ORES_ACTOR_STATE_WRONG_OWNER :
                depth && owner != who ? ORES_ACTOR_STATE_REENTRANT : ORES_ACTOR_STATE_OK;
            require(ores_actor_state_enter_continuation(&s, actor, who, &token) == expected);
            if (expected == ORES_ACTOR_STATE_OK) {
                require(token == ++generation);
                owner = who;
                stack[depth++] = token;
            } else require(token == UINT64_MAX);
        } else if (a == 3 || a == 4) {
            uint64_t token = depth ? stack[a == 3 ? depth - 1 : 0] : generation;
            ores_actor_state_result expected = !depth ? ORES_ACTOR_STATE_STALE :
                a == 4 && depth > 1 ? ORES_ACTOR_STATE_OUT_OF_ORDER : ORES_ACTOR_STATE_OK;
            require(ores_actor_state_leave_continuation(&s, 17, owner ? owner : 101, token) == expected);
            if (expected == ORES_ACTOR_STATE_OK) {
                stack[--depth] = 0;
                if (!depth) owner = 0;
            }
        } else if (a == 5) {
            require(ores_actor_state_ready_to_suspend(&s, 17) ==
                (depth ? ORES_ACTOR_STATE_BUSY_LOAN : ORES_ACTOR_STATE_OK));
        } else if (a == 6) {
            uint64_t token = depth ? stack[depth-1] : generation;
            require(ores_actor_state_check_continuation(&s, 17, owner == 101 ? 102 : 101, token) ==
                (depth ? ORES_ACTOR_STATE_WRONG_OWNER : ORES_ACTOR_STATE_STALE));
        } else {
            require(ores_actor_state_check_continuation(&s, 17, owner ? owner : 101, generation + 1) ==
                ORES_ACTOR_STATE_STALE);
        }
        require(s.depth == depth && s.active == (depth != 0));
        require(s.generation == generation && s.owner_continuation_id == owner);
        for (unsigned j = 0; j < ORES_ACTOR_STATE_MAX_NESTING; ++j)
            require(s.loan_stack[j] == (j < depth ? stack[j] : 0));
        ++transitions;
    }
    ++histories;
}
static void enumerate(unsigned *actions, unsigned at) {
    if (at == 5) { replay(actions, at); return; }
    for (unsigned a = 0; a < 8; ++a) { actions[at] = a; enumerate(actions, at + 1); }
}
int main(void) {
    unsigned actions[5];
    enumerate(actions, 0);
    ores_actor_state_scope s = {.owner_actor_id = 17, .generation = UINT64_MAX - 1};
    uint64_t final = 0, sentinel = 42;
    require(ores_actor_state_enter_continuation(&s, 17, 101, &final) == ORES_ACTOR_STATE_OK);
    require(final == UINT64_MAX);
    require(ores_actor_state_enter_continuation(&s, 17, 101, &sentinel) == ORES_ACTOR_STATE_LIMIT);
    require(sentinel == 42 && s.depth == 1);
    require(ores_actor_state_leave_continuation(&s, 17, 101, final) == ORES_ACTOR_STATE_OK);
    require(ores_actor_state_enter_continuation(&s, 17, 102, &sentinel) == ORES_ACTOR_STATE_LIMIT);
    require(sentinel == 42 && !s.active && s.depth == 0 && s.generation == UINT64_MAX);
    require(histories == 32768 && transitions == 163840);
    printf("ACTUAL_SCOPE_HISTORIES=%" PRIu64 " TRANSITIONS=%" PRIu64 " EPOCH_LIMIT=PASS\n", histories, transitions);
}
