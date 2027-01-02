#include "oreslang/runtime/NativeSourceMixedSelectV2.h"
#include <stdio.h>
#include <stdlib.h>
#define require(value) \
    do { \
        if (!(value)) { \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #value); \
            abort(); \
        } \
    } while (0)
/* main starts many more tasks than it may have channels, one after another, and gives each of them a
 * value through a channel of its own. Every third task is cancelled and may never read its value. */
enum { rounds = 1000 };
static const OresSourceValueNodeV2 nodes[] = {{ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0}};
static const OresSourceValueLayoutV2 layout = {nodes, 1, NULL, 0, 0};
struct State { int64_t round, task, sum; };
static struct State *storage(OresSourceRootContextV1 *root) {
    struct State *state = NULL;
    require(ores_source_root_storage(root, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int32_t prepare(OresSourceTaskContextV1 *task, OresSourceValueAccessV2 *out) {
    require(task);
    *out = (OresSourceValueAccessV2){0};
    return ORES_SOURCE_OP_OK;
}
static int64_t child_init(OresSourceTaskContextV1 *task, int64_t *out) {
    int64_t channel = 0, ready = 0;
    OresSourceErrorV1 error = {0};
    require(ores_source_cli_task_capture(task, 0, &channel) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_try_read_v2(channel, NULL, &ready, out, &error) == ORES_SOURCE_OP_OK && ready == 1);
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t child_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    (void)task, (void)pc, (void)out;
    abort();
}
static void child_drop(OresSourceTaskContextV1 *task) { require(task); }
static void start(struct State *state) {
    int64_t channel = 0, outcome = 0;
    require(ores_source_cli_channel_new_v2(1, &layout, &channel) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_try_write_v2(channel, state->round, NULL, &outcome) == ORES_SOURCE_OP_OK &&
            outcome == ORES_SOURCE_TRY_WRITE_ACCEPTED);
    require(ores_source_cli_task_spawn_v2(prepare, child_init, child_resume, child_drop, &channel, 1, 0, 0, 1, &layout,
                                          &state->task) == ORES_SOURCE_OP_OK);
    require(atto_source_channel_hand_over_v1(channel, 0) == ORES_SOURCE_OP_DENIED);
    require(atto_source_channel_hand_over_v1(0, state->task) == ORES_SOURCE_OP_DENIED);
    require(atto_source_channel_hand_over_v1(channel, state->task) == ORES_SOURCE_OP_OK);
    require(atto_source_channel_hand_over_v1(channel, state->task) == ORES_SOURCE_OP_DENIED);
    if (state->round % 3 == 0)
        require(ores_source_cli_task_cancel(state->task) == ORES_SOURCE_OP_OK);
}
static void finish(struct State *state) {
    int64_t value = 0;
    OresSourceErrorV1 error = {0};
    const int32_t status = ores_source_cli_task_result_v2(NULL, &value, &error);
    require(status == (state->round % 3 == 0 ? ORES_SOURCE_OP_ERROR : ORES_SOURCE_OP_OK));
    if (status == ORES_SOURCE_OP_OK) {
        require(value == state->round);
        state->sum += 1;
    }
}
static int64_t run(struct State *state) {
    for (; state->round < rounds; ++state->round) {
        start(state);
        const int32_t status = ores_source_cli_task_await(state->task, 1);
        if (status == ORES_SOURCE_AWAIT_PARKED)
            return ORES_SOURCE_ROOT_SUSPENDED;
        require(status == ORES_SOURCE_AWAIT_READY);
        finish(state);
    }
    require(state->sum == 666);
    return ORES_SOURCE_ROOT_COMPLETED;
}
int64_t oreslang_source_main_init(OresSourceRootContextV1 *root) { return run(storage(root)); }
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *root, int64_t pc) {
    struct State *state = storage(root);
    require(pc == 1);
    finish(state);
    ++state->round;
    return run(state);
}
void oreslang_source_main_retire(OresSourceRootContextV1 *root) { require(root); }
