#include "oreslang/runtime/NativeRecordRegion.h"
#include "oreslang/runtime/NativeSourceMixedSelectV2.h"
#include <stdio.h>
#include <stdlib.h>

#define require(condition)                                                                                             \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            fprintf(stderr, "probe assertion line %d: %s\n", __LINE__, #condition);                                    \
            abort();                                                                                                   \
        }                                                                                                              \
    } while (0)
static const OresSourceValueNodeV2 integer_nodes[] = {{ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0}};
static const OresSourceValueLayoutV2 integer_layout = {integer_nodes, 1, NULL, 0, 0};
static const OresSourceValueNodeV2 record_nodes[] = {
    {ORES_SOURCE_VALUE_RECORD, 0, 91, 0, 1, 1},
    {ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0},
};
static const uint64_t record_edges[] = {1};
static const OresSourceValueLayoutV2 record_layout = {record_nodes, 2, record_edges, 1, 0};

static void check_probe(void) {
    int64_t channel = 0, depth = -1, ready = -1, value = 0, outcome = 0;
    OresSourceErrorV1 error = {0};
    const int64_t data[] = {11}, other[] = {22};
    const int64_t first = ores_record_new_mutable(91, 1, data, 1);
    const int64_t second = ores_record_new_mutable(91, 1, other, 1);
    require(first && second && first != second);
    require(ores_source_cli_channel_new_v2(1, &record_layout, &channel) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_try_read_v2(channel, NULL, &ready, &value, &error) == ORES_SOURCE_OP_OK &&
            ready == 0);
    require(ores_source_cli_channel_try_write_v2(channel, first, NULL, &outcome) == ORES_SOURCE_OP_OK &&
            outcome == ORES_SOURCE_TRY_WRITE_ACCEPTED);
    require(ores_source_cli_channel_try_write_v2(channel, second, NULL, &outcome) == ORES_SOURCE_OP_OK &&
            outcome == ORES_SOURCE_TRY_WRITE_FULL);
    require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_DENIED);
    require(ores_record_get(second, 91, 0) == 22);
    require(ores_record_set(second, 91, 0, 33) == 0);
    require(ores_source_cli_channel_depth_v2(channel, &depth) == ORES_SOURCE_OP_OK && depth == 1);
    require(ores_source_cli_channel_try_read_v2(channel, NULL, &ready, &value, &error) == ORES_SOURCE_OP_OK &&
            ready == 1);
    require(ores_record_get(value, 91, 0) == 11);
    require(ores_source_cli_channel_try_write_v2(channel, second, NULL, &outcome) == ORES_SOURCE_OP_OK &&
            outcome == ORES_SOURCE_TRY_WRITE_ACCEPTED);
    require(ores_source_cli_channel_close_v2(channel) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_close_v2(channel) == ORES_SOURCE_OP_OK);
    const int64_t third = ores_record_new_mutable(91, 1, data, 1);
    require(ores_source_cli_channel_try_write_v2(channel, third, NULL, &outcome) == ORES_SOURCE_OP_OK &&
            outcome == ORES_SOURCE_TRY_WRITE_CLOSED);
    require(ores_record_get(third, 91, 0) == 11);
    require(ores_source_cli_channel_try_read_v2(channel, NULL, &ready, &value, &error) == ORES_SOURCE_OP_OK &&
            ready == 1);
    require(ores_record_get(value, 91, 0) == 33);
    require(ores_source_cli_channel_try_read_v2(channel, NULL, &ready, &value, &error) == ORES_SOURCE_OP_ERROR &&
            error.message);
    require(ores_source_cli_channel_depth_v2(channel, &depth) == ORES_SOURCE_OP_OK && depth == 0);
    int64_t empty = 0;
    require(ores_source_cli_channel_new_v2(1, &record_layout, &empty) == ORES_SOURCE_OP_OK);
    const OresSourceSelectArmV2 arms[] = {{ORES_SOURCE_SELECT_CHANNEL, empty}, {ORES_SOURCE_SELECT_CHANNEL, channel}};
    OresSourceMixedReceiptV2 receipt = {0};
    require(ores_source_cli_select_mixed_v2(arms, 2, 0, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_select_mixed_result_v2(NULL, &receipt) == ORES_SOURCE_OP_OK);
    require(receipt.ordinal == 1 && receipt.kind == ORES_SOURCE_SELECT_CHANNEL &&
            receipt.status == ORES_SOURCE_SELECT_ERROR && receipt.error.message);
}

static int32_t prepare_task(OresSourceTaskContextV1 *task, OresSourceValueAccessV2 *out) {
    require(task && out);
    *out = (OresSourceValueAccessV2){0};
    return ORES_SOURCE_OP_OK;
}
static int64_t child_init(OresSourceTaskContextV1 *task, int64_t *out) {
    (void)out;
    int64_t channel = 0, ready = 0, writer = 0;
    require(ores_source_cli_task_capture(task, 0, &channel) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_capture(task, 1, &ready) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_capture(task, 2, &writer) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_write_v2(ready, writer, NULL, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_OK);
    const int status =
        writer ? ores_source_cli_channel_write_v2(channel, 99, NULL, 2) : ores_source_cli_channel_read_v2(channel, 3);
    require(status == ORES_SOURCE_AWAIT_PARKED);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
static int64_t child_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    require(task && out);
    OresSourceErrorV1 error = {0};
    int64_t value = -1;
    if (pc == 2)
        require(ores_source_cli_channel_write_checked_result_v2(&error) == ORES_SOURCE_OP_ERROR);
    else {
        require(pc == 3);
        require(ores_source_cli_channel_read_checked_result_v2(NULL, &value, &error) == ORES_SOURCE_OP_ERROR);
        require(value == -1);
    }
    require(error.code && error.message);
    *out = 1;
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t gate_init(OresSourceTaskContextV1 *task, int64_t *out) {
    (void)out;
    int64_t gate = 0, ready = 0;
    require(ores_source_cli_task_capture(task, 0, &gate) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_capture(task, 1, &ready) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_write_v2(ready, 1, NULL, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_read_v2(gate, 2) == ORES_SOURCE_AWAIT_PARKED);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
static int64_t gate_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    require(task && pc == 2 && out);
    int64_t value = 0;
    require(ores_source_cli_channel_read_result_v2(NULL, &value) == ORES_SOURCE_OP_OK && value == 42);
    *out = value;
    return ORES_SOURCE_ROOT_COMPLETED;
}
static void child_retire(OresSourceTaskContextV1 *task) { require(task); }
struct RootState {
    int64_t full, empty, ready, writer, reader;
    int64_t gate, gate_tasks[7], ready_count, join_index;
};
static struct RootState *state(OresSourceRootContextV1 *root) {
    struct RootState *s = NULL;
    require(ores_source_root_storage(root, sizeof(*s), 8, (void **)&s) == ORES_SOURCE_OP_OK);
    return s;
}
static int64_t resume(OresSourceRootContextV1 *root, int64_t pc) {
    struct RootState *s = state(root);
    int64_t value = 0;
    OresSourceErrorV1 error = {0};
    int status;
    if (pc == 7) {
        require(ores_source_cli_channel_read_result_v2(NULL, &value) == ORES_SOURCE_OP_OK && value == 1);
        if (++s->ready_count < 7) {
            status = ores_source_cli_channel_read_v2(s->ready, 7);
            if (status == ORES_SOURCE_AWAIT_PARKED)
                return ORES_SOURCE_ROOT_SUSPENDED;
            require(status == ORES_SOURCE_AWAIT_READY);
            return resume(root, 7);
        }
        for (int i = 0; i < 7; ++i) {
            require(ores_source_cli_channel_try_write_v2(s->gate, 42, NULL, &value) == ORES_SOURCE_OP_OK &&
                    value == ORES_SOURCE_TRY_WRITE_ACCEPTED);
        }
        status = ores_source_cli_task_await(s->gate_tasks[0], 8);
        if (status == ORES_SOURCE_AWAIT_PARKED)
            return ORES_SOURCE_ROOT_SUSPENDED;
        require(status == ORES_SOURCE_AWAIT_READY);
        return resume(root, 8);
    }
    if (pc == 8) {
        require(ores_source_cli_task_result_v2(NULL, &value, &error) == ORES_SOURCE_OP_OK && value == 42);
        if (++s->join_index == 7)
            return ORES_SOURCE_ROOT_COMPLETED;
        status = ores_source_cli_task_await(s->gate_tasks[s->join_index], 8);
        if (status == ORES_SOURCE_AWAIT_PARKED)
            return ORES_SOURCE_ROOT_SUSPENDED;
        require(status == ORES_SOURCE_AWAIT_READY);
        return resume(root, 8);
    }
    if (pc == 1 || pc == 2) {
        require(ores_source_cli_channel_read_result_v2(NULL, &value) == ORES_SOURCE_OP_OK);
        require(value == 0 || value == 1);
        if (pc == 1) {
            status = ores_source_cli_channel_read_v2(s->ready, 2);
            if (status == ORES_SOURCE_AWAIT_PARKED)
                return ORES_SOURCE_ROOT_SUSPENDED;
            require(status == ORES_SOURCE_AWAIT_READY);
            return resume(root, 2);
        }
        require(ores_source_cli_channel_close_v2(s->full) == ORES_SOURCE_OP_OK);
        require(ores_source_cli_channel_close_v2(s->empty) == ORES_SOURCE_OP_OK);
        status = ores_source_cli_task_await(s->writer, 3);
        if (status == ORES_SOURCE_AWAIT_PARKED)
            return ORES_SOURCE_ROOT_SUSPENDED;
        require(status == ORES_SOURCE_AWAIT_READY);
        return resume(root, 3);
    }
    require(ores_source_cli_task_result_v2(NULL, &value, &error) == ORES_SOURCE_OP_OK && value == 1);
    if (pc == 3) {
        status = ores_source_cli_task_await(s->reader, 4);
        if (status == ORES_SOURCE_AWAIT_PARKED)
            return ORES_SOURCE_ROOT_SUSPENDED;
        require(status == ORES_SOURCE_AWAIT_READY);
        return resume(root, 4);
    }
    require(pc == 4);
    require(ores_source_cli_channel_read_v2(s->full, 5) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_channel_read_result_v2(NULL, &value) == ORES_SOURCE_OP_OK && value == 42);
    require(ores_source_cli_channel_read_v2(s->full, 6) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_channel_read_checked_result_v2(NULL, &value, &error) == ORES_SOURCE_OP_ERROR &&
            error.message);
    require(ores_source_cli_channel_new_v2(7, &integer_layout, &s->gate) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_new_v2(7, &integer_layout, &s->ready) == ORES_SOURCE_OP_OK);
    const int64_t gate_captures[] = {s->gate, s->ready};
    for (int i = 0; i < 7; ++i) {
        require(ores_source_cli_task_spawn_v2(prepare_task, gate_init, gate_resume, child_retire, gate_captures, 2, 0,
                                              0, 3, &integer_layout, &s->gate_tasks[i]) == ORES_SOURCE_OP_OK);
    }
    status = ores_source_cli_channel_read_v2(s->ready, 7);
    if (status == ORES_SOURCE_AWAIT_PARKED)
        return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return resume(root, 7);
}
int64_t oreslang_source_main_init(OresSourceRootContextV1 *root) {
    check_probe();
    struct RootState *s = state(root);
    require(ores_source_cli_channel_new_v2(1, &integer_layout, &s->full) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_new_v2(1, &integer_layout, &s->empty) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_new_v2(2, &integer_layout, &s->ready) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_write_v2(s->full, 42, NULL, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_OK);
    const int64_t writer[] = {s->full, s->ready, 1};
    const int64_t reader[] = {s->empty, s->ready, 0};
    require(ores_source_cli_task_spawn_v2(prepare_task, child_init, child_resume, child_retire, writer, 3, 0, 0, 3,
                                          &integer_layout, &s->writer) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_spawn_v2(prepare_task, child_init, child_resume, child_retire, reader, 3, 0, 0, 3,
                                          &integer_layout, &s->reader) == ORES_SOURCE_OP_OK);
    const int status = ores_source_cli_channel_read_v2(s->ready, 1);
    if (status == ORES_SOURCE_AWAIT_PARKED)
        return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return resume(root, 1);
}
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *root, int64_t pc) { return resume(root, pc); }
void oreslang_source_main_retire(OresSourceRootContextV1 *root) { require(root); }
