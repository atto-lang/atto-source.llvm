#include "oreslang/runtime/NativeSourceMixedSelectV2.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include <stdlib.h>
#include <string.h>
#define require(value) do { if (!(value)) abort(); } while (0)
static const OresSourceValueNodeV2 integer_node[] = {{ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0}};
static const OresSourceValueNodeV2 text_node[] = {{ORES_SOURCE_VALUE_STRING, 0, 0, 0, 0, 0}};
static const OresSourceValueNodeV2 bool_node[] = {{ORES_SOURCE_VALUE_BOOL, 0, 0, 0, 0, 0}};
static const OresSourceValueLayoutV2 integer = {integer_node, 1, NULL, 0, 0};
static const OresSourceValueLayoutV2 text = {text_node, 1, NULL, 0, 0};
static const OresSourceValueLayoutV2 boolean = {bool_node, 1, NULL, 0, 0};
struct TaskState { int64_t tail, ready, row, stop; };
static struct TaskState *task_storage(OresSourceTaskContextV1 *task) {
    struct TaskState *state = NULL;
    require(ores_source_cli_task_storage(task, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int32_t prepare(OresSourceTaskContextV1 *task, OresSourceValueAccessV2 *access) {
    require(task_storage(task));
    *access = (OresSourceValueAccessV2){0};
    return ORES_SOURCE_OP_OK;
}
static int64_t task_return(OresSourceTaskContextV1 *task, int64_t *out) {
    require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_OK);
    OresSourceErrorV1 error = {0};
    require(ores_source_cli_tail_close(task_storage(task)->tail, &error) == ORES_SOURCE_OP_OK);
    *out = 0;
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t task_line(OresSourceTaskContextV1 *task, int64_t *out) {
    OresSourceMixedReceiptV2 receipt = {0};
    require(ores_source_cli_select_mixed_result_v2(NULL, &receipt) == ORES_SOURCE_OP_OK);
    require(receipt.kind == ORES_SOURCE_SELECT_STREAM && receipt.ordinal == 0 && receipt.status == ORES_SOURCE_SELECT_VALUE);
    const int status = ores_source_cli_channel_write_v2(task_storage(task)->row, receipt.value, NULL, 3);
    if (status == ORES_SOURCE_AWAIT_PARKED) return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return task_return(task, out);
}
static int64_t task_select(OresSourceTaskContextV1 *task, int64_t *out) {
    require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_OK);
    struct TaskState *state = task_storage(task);
    const OresSourceSelectArmV2 arms[] = {{ORES_SOURCE_SELECT_STREAM, state->tail}, {ORES_SOURCE_SELECT_CHANNEL, state->stop}};
    const int status = ores_source_cli_select_mixed_v2(arms, 2, 0, 2);
    if (status == ORES_SOURCE_AWAIT_PARKED) return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return task_line(task, out);
}
static int64_t task_init(OresSourceTaskContextV1 *task, int64_t *out) {
    struct TaskState *state = task_storage(task);
    int64_t path = 0;
    require(ores_source_cli_task_capture(task, 0, &path) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_capture(task, 1, &state->ready) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_capture(task, 2, &state->row) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_capture(task, 3, &state->stop) == ORES_SOURCE_OP_OK);
    OresSourceErrorV1 error = {0};
    require(ores_source_cli_tail_open(path, 1, &state->tail, &error) == ORES_SOURCE_OP_OK);
    int64_t count = 0;
    require(ores_source_cli_tail_initial_count(state->tail, &count) == ORES_SOURCE_OP_OK && count == 1);
    require(ores_source_cli_tail_initial_release(state->tail) == ORES_SOURCE_OP_OK);
    const int status = ores_source_cli_channel_write_v2(state->ready, state->tail, NULL, 1);
    if (status == ORES_SOURCE_AWAIT_PARKED) return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return task_select(task, out);
}
static int64_t task_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    if (pc == 1) return task_select(task, out);
    if (pc == 2) return task_line(task, out);
    require(pc == 3);
    return task_return(task, out);
}
struct RootState { int64_t ready, row, stop, task; int step; };
static struct RootState *storage(OresSourceRootContextV1 *root) {
    struct RootState *state = NULL;
    require(ores_source_root_storage(root, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int64_t next(OresSourceRootContextV1 *root);
static int64_t consume(OresSourceRootContextV1 *root) {
    struct RootState *state = storage(root);
    OresSourceErrorV1 error = {0};
    if (state->step == 0) {
        int64_t task_tail = 0, count = 9;
        require(ores_source_cli_channel_read_result_v2(NULL, &task_tail) == ORES_SOURCE_OP_OK && task_tail);
        require(ores_source_cli_tail_initial_count(task_tail, &count) == ORES_SOURCE_OP_DENIED && count == 9);
    } else if (state->step == 1) {
        require(ores_source_cli_write_result(&error) == ORES_SOURCE_OP_OK);
    } else if (state->step == 2) {
        OresSourceMixedReceiptV2 receipt = {0};
        require(ores_source_cli_select_mixed_result_v2(NULL, &receipt) == ORES_SOURCE_OP_OK && receipt.kind == ORES_SOURCE_SELECT_CHANNEL);
        const char *bytes = NULL; size_t length = 0;
        require(ores_string_region_view(receipt.value, &bytes, &length) && length == 5 && !memcmp(bytes, "caf\303\251", 5));
    } else {
        int64_t result = -1;
        require(ores_source_cli_task_result_v2(NULL, &result, &error) == ORES_SOURCE_OP_OK && result == 0);
    }
    ++state->step;
    return next(root);
}
static int64_t next(OresSourceRootContextV1 *root) {
    struct RootState *state = storage(root);
    int status = 0;
    if (state->step == 0) status = ores_source_cli_channel_read_v2(state->ready, 1);
    else if (state->step == 1) status = ores_source_cli_write(1, ores_string_literal("ready", 5), 1, 2);
    else if (state->step == 2) {
        const OresSourceSelectArmV2 arms[] = {{ORES_SOURCE_SELECT_CHANNEL, state->row}, {ORES_SOURCE_SELECT_TASK, state->task}};
        status = ores_source_cli_select_mixed_v2(arms, 2, 0, 3);
    } else if (state->step == 3) status = ores_source_cli_task_await(state->task, 4);
    else return ORES_SOURCE_ROOT_COMPLETED;
    if (status == ORES_SOURCE_AWAIT_PARKED) return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return consume(root);
}
int64_t oreslang_source_main_init(OresSourceRootContextV1 *root) {
    struct RootState *state = storage(root);
    int64_t path = 0;
    require(ores_source_cli_arg(0, &path) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_new_v2(1, &integer, &state->ready) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_new_v2(1, &text, &state->row) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_new_v2(1, &boolean, &state->stop) == ORES_SOURCE_OP_OK);
    const int64_t captures[] = {path, state->ready, state->row, state->stop};
    require(ores_source_cli_task_spawn_v2(prepare, task_init, task_resume, NULL, captures, 4, 0, 1, 14, &integer, &state->task) == ORES_SOURCE_OP_OK);
    return next(root);
}
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *root, int64_t pc) {
    require(pc == storage(root)->step + 1);
    return consume(root);
}
void oreslang_source_main_retire(OresSourceRootContextV1 *root) { require(storage(root)->step == 4); }
