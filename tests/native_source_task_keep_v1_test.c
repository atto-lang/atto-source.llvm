#include "oreslang/runtime/NativeSourceMixedSelectV2.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#define require(value) \
    do { \
        if (!(value)) { \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #value); \
            abort(); \
        } \
    } while (0)
/* A program stores two tasks that a function inside a `task scope` block started. The function ends
 * without waiting for them, the block waits, and their results can be read after the block. */
static const OresSourceValueNodeV2 nodes[] = {{ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0}};
static const OresSourceValueLayoutV2 layout = {nodes, 1, NULL, 0, 0};
static atomic_int ended;
struct State { int64_t block, function, gate, tasks[2]; };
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
static int64_t child_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    require(task && pc == 1);
    require(ores_source_cli_channel_read_result_v2(NULL, out) == ORES_SOURCE_OP_OK);
    atomic_fetch_add(&ended, 1);
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t child_init(OresSourceTaskContextV1 *task, int64_t *out) {
    int64_t gate = 0;
    require(ores_source_cli_task_capture(task, 0, &gate) == ORES_SOURCE_OP_OK);
    if (ores_source_cli_channel_read_v2(gate, 1) == ORES_SOURCE_AWAIT_READY)
        return child_resume(task, 1, out);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
static void child_drop(OresSourceTaskContextV1 *task) { require(task); }
static int64_t after_block(OresSourceRootContextV1 *root) {
    struct State *state = storage(root);
    require(ores_source_cli_task_scope_result() == ORES_SOURCE_OP_OK);
    require(atomic_load(&ended) == 2);
    int64_t sum = 0;
    for (int i = 0; i < 2; ++i) {
        int64_t value = 0;
        OresSourceErrorV1 error = {0};
        require(ores_source_cli_task_await(state->tasks[i], 3) == ORES_SOURCE_AWAIT_READY);
        require(ores_source_cli_task_result_v2(NULL, &value, &error) == ORES_SOURCE_OP_OK);
        sum += value;
    }
    require(sum == 42);
    return ORES_SOURCE_ROOT_COMPLETED;
}
int64_t oreslang_source_main_init(OresSourceRootContextV1 *root) {
    struct State *state = storage(root);
    require(ores_source_cli_channel_new_v2(2, &layout, &state->gate) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_scope_open(&state->block) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_scope_begin(&state->function) == ORES_SOURCE_OP_OK);
    for (int i = 0; i < 2; ++i) {
        require(ores_source_cli_task_spawn_v2(prepare, child_init, child_resume, child_drop, &state->gate, 1, 0, 0, 1,
                                              &layout, &state->tasks[i]) == ORES_SOURCE_OP_OK);
        require(ores_source_cli_task_keep(state->tasks[i]) == ORES_SOURCE_OP_OK);
    }
    require(ores_source_cli_task_keep(state->tasks[0]) == ORES_SOURCE_OP_OK); /* storing it again is fine */
    require(ores_source_cli_task_scope_finish(state->function, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_task_scope_result() == ORES_SOURCE_OP_OK);
    require(atomic_load(&ended) == 0);
    for (int i = 0; i < 2; ++i) {
        require(ores_source_cli_channel_write_v2(state->gate, 20 + 2 * i, NULL, 1) == ORES_SOURCE_AWAIT_READY);
        require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_OK);
    }
    if (ores_source_cli_task_scope_close(state->block, 0, 2) == ORES_SOURCE_AWAIT_READY)
        return after_block(root);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *root, int64_t pc) {
    require(pc == 2);
    return after_block(root);
}
void oreslang_source_main_retire(OresSourceRootContextV1 *root) { require(root && atomic_load(&ended) == 2); }
