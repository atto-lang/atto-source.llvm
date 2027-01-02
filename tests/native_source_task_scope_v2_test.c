#include "oreslang/runtime/NativeSourceMixedSelectV2.h"
#include <stdatomic.h>
#include <stdlib.h>
#define require(value) do { if (!(value)) abort(); } while (0)
static const OresSourceValueNodeV2 nodes[] = {{ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0}};
static const OresSourceValueLayoutV2 layout = {nodes, 1, NULL, 0, 0};
static atomic_int child_retired, parent_retired;
static int32_t prepare(OresSourceTaskContextV1 *task, OresSourceValueAccessV2 *out) {
    require(task);
    *out = (OresSourceValueAccessV2){0};
    return ORES_SOURCE_OP_OK;
}
static int64_t fail_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    (void)task; (void)pc; (void)out;
    abort(); /* Cancelled tasks physically retire, without resuming guest code. */
}
static int64_t child_init(OresSourceTaskContextV1 *task, int64_t *out) {
    (void)out;
    int64_t ready = 0, blocked = 0;
    require(ores_source_cli_task_capture(task, 0, &ready) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_capture(task, 1, &blocked) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_write_v2(ready, 42, NULL, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_read_v2(blocked, 2) == ORES_SOURCE_AWAIT_PARKED);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
static void child_drop(OresSourceTaskContextV1 *task) { require(task); atomic_fetch_add(&child_retired, 1); }
static int64_t parent_init(OresSourceTaskContextV1 *task, int64_t *out) {
    (void)out;
    int64_t scope = 0, child = 0, captures[2] = {0};
    require(ores_source_cli_task_capture(task, 0, &captures[0]) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_capture(task, 1, &captures[1]) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_scope_begin(&scope) == ORES_SOURCE_OP_OK && scope);
    require(ores_source_cli_task_spawn_v2(prepare, child_init, fail_resume, child_drop, captures, 2,
        0, 0, 3, &layout, &child) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_await(child, 1) == ORES_SOURCE_AWAIT_PARKED);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
static void parent_drop(OresSourceTaskContextV1 *task) {
    require(task && atomic_load(&child_retired)==1);
    atomic_fetch_add(&parent_retired, 1);
}
struct State { int64_t scope, parent, ready, blocked; };
static struct State *storage(OresSourceRootContextV1 *root) {
    struct State *state = NULL;
    require(ores_source_root_storage(root, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int64_t finish(OresSourceRootContextV1 *root) {
    require(root && ores_source_cli_task_scope_result() == ORES_SOURCE_OP_OK);
    require(atomic_load(&child_retired) == 1 && atomic_load(&parent_retired) == 1);
    require(ores_source_cli_task_await(storage(root)->parent, 3) == ORES_SOURCE_AWAIT_DENIED);
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t cancel(OresSourceRootContextV1 *root) {
    int64_t value = 0;
    require(ores_source_cli_channel_read_result_v2(NULL, &value) == ORES_SOURCE_OP_OK && value == 42);
    require(atomic_load(&child_retired) == 0 && atomic_load(&parent_retired) == 0);
    const int status = ores_source_cli_task_scope_finish(storage(root)->scope, 2);
    require(status == ORES_SOURCE_AWAIT_PARKED);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
int64_t oreslang_source_main_init(OresSourceRootContextV1 *root) {
    struct State *state = storage(root);
    require(ores_source_cli_channel_new_v2(1, &layout, &state->ready) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_new_v2(1, &layout, &state->blocked) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_scope_begin(&state->scope) == ORES_SOURCE_OP_OK);
    const int64_t captures[] = {state->ready, state->blocked};
    require(ores_source_cli_task_spawn_v2(prepare, parent_init, fail_resume, parent_drop, captures,
        2, 0, 0, 3, &layout, &state->parent) == ORES_SOURCE_OP_OK);
    const int status = ores_source_cli_channel_read_v2(state->ready, 1);
    require(status == ORES_SOURCE_AWAIT_PARKED);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *root, int64_t pc) {
    if (pc == 1) return cancel(root);
    require(pc == 2);
    return finish(root);
}
void oreslang_source_main_retire(OresSourceRootContextV1 *root) { require(root && atomic_load(&parent_retired) == 1); }
