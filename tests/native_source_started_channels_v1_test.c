// Channel reads and writes that `nb` starts: their order among each other and with
// frames that wait, what they give when the channel closes, and who they outlive.
#include "oreslang/runtime/NativeRecordRegion.h"
#include "oreslang/runtime/NativeSourceMixedSelectV2.h"
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#define require(condition)                                                                                             \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            fprintf(stderr, "started channel assertion line %d: %s\n", __LINE__, #condition);                          \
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

static int64_t channel_of(uint64_t capacity) {
    int64_t channel = 0;
    require(ores_source_cli_channel_new_v2(capacity, &integer_layout, &channel) == ORES_SOURCE_OP_OK);
    return channel;
}
static int64_t start_read(int64_t channel) {
    int64_t handle = 0;
    require(atto_source_channel_start_read_v1(channel, &handle) == ORES_SOURCE_OP_OK && handle > 0);
    return handle;
}
static int64_t start_write(int64_t channel, int64_t value) {
    int64_t handle = 0;
    require(atto_source_channel_start_write_v1(channel, value, NULL, &handle) == ORES_SOURCE_OP_OK);
    return handle;
}
static void write_now(int64_t channel, int64_t value) {
    require(ores_source_cli_channel_write_v2(channel, value, NULL, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_OK);
}
static int64_t read_now(int64_t channel) {
    int64_t value = -1;
    require(ores_source_cli_channel_read_v2(channel, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_channel_read_result_v2(NULL, &value) == ORES_SOURCE_OP_OK);
    return value;
}
static int64_t ended(int64_t handle) {
    int64_t value = -1;
    OresSourceErrorV1 error = {0};
    require(ores_source_cli_task_await(handle, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_task_result_v2(NULL, &value, &error) == ORES_SOURCE_OP_OK);
    return value;
}
static void failed(int64_t handle) {
    int64_t value = -1;
    OresSourceErrorV1 error = {0};
    require(ores_source_cli_task_await(handle, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_task_result_v2(NULL, &value, &error) == ORES_SOURCE_OP_ERROR && error.message);
}
static int64_t depth(int64_t channel) {
    int64_t value = -1;
    require(ores_source_cli_channel_depth_v2(channel, &value) == ORES_SOURCE_OP_OK);
    return value;
}

// Nothing here waits, so one frame can check it from start to end.
static void check_order(void) {
    int64_t outcome = 0, ready = -1, value = 0;
    OresSourceErrorV1 error = {0};
    const int64_t reads = channel_of(1);
    const int64_t first = start_read(reads), second = start_read(reads), dropped = start_read(reads);
    require(ores_source_cli_task_discard_result(dropped) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_try_read_v2(reads, NULL, &ready, &value, &error) == ORES_SOURCE_OP_OK && ready == 0);
    write_now(reads, 11); // each goes to a read that was there before
    write_now(reads, 12);
    write_now(reads, 13);
    write_now(reads, 14);
    require(depth(reads) == 1 && read_now(reads) == 14);
    require(ended(second) == 12 && ended(first) == 11);

    const int64_t writes = channel_of(1);
    const int64_t one = start_write(writes, 1), two = start_write(writes, 2), three = start_write(writes, 3);
    require(depth(writes) == 1 && ended(one) == 0);
    require(ores_source_cli_channel_try_write_v2(writes, 9, NULL, &outcome) == ORES_SOURCE_OP_OK &&
            outcome == ORES_SOURCE_TRY_WRITE_FULL);
    require(read_now(writes) == 1 && read_now(writes) == 2 && depth(writes) == 1);
    require(ended(three) == 0 && ended(two) == 0);
    require(ended(start_read(writes)) == 3 && depth(writes) == 0);
}
static void check_close(void) {
    const int64_t reads = channel_of(1), writes = channel_of(1);
    const int64_t waits = start_read(reads), unheard = start_read(reads);
    require(unheard > 0);
    write_now(writes, 5);
    const int64_t late = start_write(writes, 6);
    require(ores_source_cli_channel_close_v2(reads) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_close_v2(writes) == ORES_SOURCE_OP_OK);
    failed(waits);
    failed(late);
    require(ended(start_read(writes)) == 5); // what was accepted stays readable
    failed(start_read(writes));
    failed(start_write(writes, 7));
}
// A scope that ends does not wait for what it started, and the value still arrives.
static void check_scope(void) {
    int64_t scope = 0;
    const int64_t channel = channel_of(1);
    require(ores_source_cli_task_scope_begin(&scope) == ORES_SOURCE_OP_OK);
    write_now(channel, 41);
    require(start_write(channel, 42) > 0);
    require(ores_source_cli_task_scope_finish(scope, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_task_scope_result() == ORES_SOURCE_OP_OK);
    require(read_now(channel) == 41 && read_now(channel) == 42);
}
static void check_owned(void) {
    int64_t channel = 0, handle = 0;
    const int64_t data[] = {33};
    require(ores_source_cli_channel_new_v2(1, &record_layout, &channel) == ORES_SOURCE_OP_OK);
    const int64_t record = ores_record_new_mutable(91, 1, data, 1);
    require(atto_source_channel_start_write_v1(channel, record, NULL, NULL) == ORES_SOURCE_OP_DENIED);
    require(atto_source_channel_start_write_v1(channel, record, NULL, &handle) == ORES_SOURCE_OP_OK);
    require(ended(handle) == 0);
    require(ores_record_get(ended(start_read(channel)), 91, 0) == 33);
    require(atto_source_channel_start_read_v1(INT64_MAX, &handle) == ORES_SOURCE_OP_DENIED);
}
static void check_select(void) {
    OresSourceMixedReceiptV2 receipt = {0};
    const int64_t channel = channel_of(1);
    const int64_t first = start_read(channel), second = start_read(channel);
    write_now(channel, 21);
    const OresSourceSelectArmV2 arms[] = {
        {ORES_SOURCE_SELECT_TASK, second}, {ORES_SOURCE_SELECT_TASK, first}, {ORES_SOURCE_SELECT_CHANNEL, channel}};
    require(ores_source_cli_select_mixed_v2(arms, 3, 0, 1) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_select_mixed_result_v2(NULL, &receipt) == ORES_SOURCE_OP_OK);
    require(receipt.ordinal == 1 && receipt.status == ORES_SOURCE_SELECT_VALUE && receipt.value == 21);
    write_now(channel, 22);
    require(ended(second) == 22);
}

static int32_t prepare_task(OresSourceTaskContextV1 *task, OresSourceValueAccessV2 *out) {
    require(task && out);
    *out = (OresSourceValueAccessV2){0};
    return ORES_SOURCE_OP_OK;
}
static void task_retire(OresSourceTaskContextV1 *task) { require(task); }
// Leaves a write behind that does not fit yet.
static int64_t leaves_init(OresSourceTaskContextV1 *task, int64_t *out) {
    int64_t channel = 0;
    require(ores_source_cli_task_capture(task, 0, &channel) == ORES_SOURCE_OP_OK);
    require(start_write(channel, 2) > 0);
    *out = 1;
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t no_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    (void)task, (void)pc, (void)out;
    abort();
}
// The tasks whose read is in the line. Another carrier may run main meanwhile.
static atomic_int in_line;
// Says that it is about to wait for a value, and waits.
static int64_t waits_init(OresSourceTaskContextV1 *task, int64_t *out) {
    (void)out;
    int64_t values = 0, ready = 0;
    require(ores_source_cli_task_capture(task, 0, &values) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_capture(task, 1, &ready) == ORES_SOURCE_OP_OK);
    write_now(ready, 1);
    require(ores_source_cli_channel_read_v2(values, 2) == ORES_SOURCE_AWAIT_PARKED);
    atomic_fetch_add(&in_line, 1);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
static int64_t waits_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    require(task && pc == 2);
    require(ores_source_cli_channel_read_result_v2(NULL, out) == ORES_SOURCE_OP_OK);
    return ORES_SOURCE_ROOT_COMPLETED;
}
struct RootState {
    int64_t full, values, ready, leaves, waits, cancelled, started;
};
static struct RootState *state(OresSourceRootContextV1 *root) {
    struct RootState *s = NULL;
    require(ores_source_root_storage(root, sizeof(*s), 8, (void **)&s) == ORES_SOURCE_OP_OK);
    return s;
}
static int64_t spawn(OresSourceTaskInitV1 init, OresSourceTaskResumeV1 resume, int64_t channel, int64_t ready) {
    int64_t task = 0;
    const int64_t captures[] = {channel, ready};
    require(ores_source_cli_task_spawn_v2(prepare_task, init, resume, task_retire, captures, 2, 0, 0, 3, &integer_layout,
                                          &task) == ORES_SOURCE_OP_OK);
    return task;
}
static int64_t resume(OresSourceRootContextV1 *root, int64_t pc);
static int64_t go_on(OresSourceRootContextV1 *root, int32_t status, int64_t pc) {
    if (status == ORES_SOURCE_AWAIT_PARKED)
        return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return resume(root, pc);
}
static int64_t resume(OresSourceRootContextV1 *root, int64_t pc) {
    struct RootState *s = state(root);
    int64_t value = 0;
    OresSourceErrorV1 error = {0};
    switch (pc) {
    case 1: // the task is over, and its write still gets its turn
        require(ores_source_cli_task_result_v2(NULL, &value, &error) == ORES_SOURCE_OP_OK && value == 1);
        require(read_now(s->full) == 1 && read_now(s->full) == 2);
        s->cancelled = spawn(waits_init, waits_resume, s->values, s->ready);
        return go_on(root, ores_source_cli_channel_read_v2(s->ready, 2), 2);
    case 2:
        require(ores_source_cli_channel_read_result_v2(NULL, &value) == ORES_SOURCE_OP_OK && value == 1);
        s->waits = spawn(waits_init, waits_resume, s->values, s->ready);
        return go_on(root, ores_source_cli_channel_read_v2(s->ready, 3), 3);
    case 3: // two frames wait, and a read is started behind them; then the first frame gives up
        require(ores_source_cli_channel_read_result_v2(NULL, &value) == ORES_SOURCE_OP_OK && value == 1);
        while (atomic_load(&in_line) != 2)
            sched_yield();
        s->started = start_read(s->values);
        write_now(s->values, 31);
        require(ores_source_cli_task_cancel(s->cancelled) == ORES_SOURCE_OP_OK);
        return go_on(root, ores_source_cli_task_await(s->waits, 4), 4);
    case 4:
        require(ores_source_cli_task_result_v2(NULL, &value, &error) == ORES_SOURCE_OP_OK && value == 31);
        // The line behind is the started read, and then this frame.
        write_now(s->values, 32);
        write_now(s->values, 33);
        require(ended(s->started) == 32 && read_now(s->values) == 33);
        return go_on(root, ores_source_cli_task_await(s->cancelled, 5), 5);
    default:
        require(pc == 5);
        (void)ores_source_cli_task_result_v2(NULL, &value, &error); // it was cancelled
        // Neither a read that never gets a value nor a write without room keeps the program.
        write_now(s->full, 1);
        require(start_write(s->full, 2) > 0 && start_read(s->values) > 0);
        return ORES_SOURCE_ROOT_COMPLETED;
    }
}
int64_t oreslang_source_main_init(OresSourceRootContextV1 *root) {
    check_order();
    check_close();
    check_scope();
    check_owned();
    check_select();
    struct RootState *s = state(root);
    s->full = channel_of(1);
    s->values = channel_of(1);
    s->ready = channel_of(2);
    write_now(s->full, 1);
    s->leaves = spawn(leaves_init, no_resume, s->full, s->ready);
    return go_on(root, ores_source_cli_task_await(s->leaves, 1), 1);
}
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *root, int64_t pc) { return resume(root, pc); }
void oreslang_source_main_retire(OresSourceRootContextV1 *root) { require(root); }
