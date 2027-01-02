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
/* What `Future.all`, `settle`, `map` and `flat_map` are made of: waiting for Futures without using
 * them up, asking how one ended, a Future that goes to another task and comes back, a channel
 * without room, and a channel that outlives the task that made it. */
static const OresSourceValueNodeV2 int_nodes[] = {{ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0}};
static const OresSourceValueLayoutV2 number = {int_nodes, 1, NULL, 0, 0};
static const OresSourceValueNodeV2 future_nodes[] = {{ORES_SOURCE_VALUE_FUTURE, 0, 0, 0, 0, 0}};
static const OresSourceValueLayoutV2 future = {future_nodes, 1, NULL, 0, 0};
static const OresSourceValueNodeV2 channel_nodes[] = {{ORES_SOURCE_VALUE_CHANNEL, 0, 0, 0, 1, 0},
                                                      {ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0}};
static const uint64_t channel_edges[] = {1};
static const OresSourceValueLayoutV2 channel = {channel_nodes, 2, channel_edges, 1, 0};
struct State {
    int64_t at, gate, never, futures, channels, narrow, got;
    int64_t first, second, failed, watch, observer, received;
};
static struct State *storage(OresSourceRootContextV1 *root) {
    struct State *state = NULL;
    require(ores_source_root_storage(root, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int32_t pair_size(void *context, int64_t array, int64_t *out) {
    require(context && array == 1);
    *out = 2;
    return 1;
}
static int32_t pair_get(void *context, int64_t array, int64_t index, int64_t *out) {
    require(array == 1);
    *out = ((const int64_t *)context)[index];
    return 1;
}
static int64_t new_channel(uint64_t capacity, const OresSourceValueLayoutV2 *layout) {
    int64_t out = 0;
    require(ores_source_cli_channel_new_v2(capacity, layout, &out) == ORES_SOURCE_OP_OK);
    return out;
}
static int64_t captured(OresSourceTaskContextV1 *task, uint64_t index) {
    int64_t out = 0;
    require(ores_source_cli_task_capture(task, index, &out) == ORES_SOURCE_OP_OK);
    return out;
}
static int64_t state_of(int64_t task) {
    int64_t out = -1;
    require(atto_source_future_state_v1(task, &out) == ORES_SOURCE_OP_OK);
    return out;
}
static int64_t closed(int64_t id) {
    int64_t out = -1;
    require(atto_source_channel_is_closed_v1(id, &out) == ORES_SOURCE_OP_OK);
    return out;
}
static int64_t try_write(int64_t id, int64_t value) {
    int64_t outcome = 0;
    require(ores_source_cli_channel_try_write_v2(id, value, NULL, &outcome) == ORES_SOURCE_OP_OK);
    return outcome;
}
static int64_t watch(const OresSourceValueAccessV2 *access, int64_t futures) {
    int64_t out = 0;
    require(atto_source_future_watch_v1(access, futures, &out) == ORES_SOURCE_OP_OK);
    return out;
}
static int64_t result(void) {
    int64_t value = -1;
    OresSourceErrorV1 error = {0};
    require(ores_source_cli_task_result_v2(NULL, &value, &error) == ORES_SOURCE_OP_OK);
    return value;
}
static int64_t read_result(void) {
    int64_t value = -1;
    require(ores_source_cli_channel_read_result_v2(NULL, &value) == ORES_SOURCE_OP_OK);
    return value;
}

static int32_t prepare(OresSourceTaskContextV1 *task, OresSourceValueAccessV2 *out) {
    require(task);
    *out = (OresSourceValueAccessV2){0};
    return ORES_SOURCE_OP_OK;
}
static void drop(OresSourceTaskContextV1 *task) { require(task); }
/* Gives the number that it reads from its first channel. */
static int64_t reader_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    require(task && pc == 1);
    *out = read_result();
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t reader(OresSourceTaskContextV1 *task, int64_t *out) {
    if (ores_source_cli_channel_read_v2(captured(task, 0), 1) == ORES_SOURCE_AWAIT_READY)
        return reader_resume(task, 1, out);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
static int64_t failing(OresSourceTaskContextV1 *task, int64_t *out) {
    require(task && out);
    return ORES_SOURCE_ROOT_FAILED;
}
/* Ends as cancelled, although nobody cancelled it. */
static int64_t gives_up(OresSourceTaskContextV1 *task, int64_t *out) {
    require(out && atto_source_task_end_cancelled_v1() == ORES_SOURCE_OP_OK);
    require(ores_source_cli_channel_read_v2(captured(task, 0), 1) != ORES_SOURCE_AWAIT_DENIED);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
/* Takes a Future out of the first channel, says so in the second, and waits at the third. */
static int64_t observer_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    require(pc == 1 && out);
    require(state_of(read_result()) == ATTO_SOURCE_FUTURE_RUNS);
    require(try_write(captured(task, 1), 1) == ORES_SOURCE_TRY_WRITE_ACCEPTED);
    require(ores_source_cli_channel_read_v2(captured(task, 2), 2) == ORES_SOURCE_AWAIT_PARKED);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
static int64_t observer(OresSourceTaskContextV1 *task, int64_t *out) {
    if (ores_source_cli_channel_read_v2(captured(task, 0), 1) == ORES_SOURCE_AWAIT_READY)
        return observer_resume(task, 1, out);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
/* Sends a channel of its own with a number in it, and ends. */
static int64_t maker(OresSourceTaskContextV1 *task, int64_t *out) {
    const int64_t made = new_channel(1, &number);
    require(try_write(made, 7) == ORES_SOURCE_TRY_WRITE_ACCEPTED);
    require(try_write(captured(task, 0), made) == ORES_SOURCE_TRY_WRITE_ACCEPTED);
    *out = 0;
    return ORES_SOURCE_ROOT_COMPLETED;
}
typedef int64_t (*Init)(OresSourceTaskContextV1 *, int64_t *);
typedef int64_t (*Resume)(OresSourceTaskContextV1 *, int64_t, int64_t *);
static int64_t start(Init init, Resume resume, const int64_t *channels, uint64_t count) {
    int64_t out = 0;
    require(ores_source_cli_task_spawn_v2(prepare, init, resume, drop, channels, count, 0, 0, (1u << count) - 1, &number,
                                          &out) == ORES_SOURCE_OP_OK);
    return out;
}

/* Every wait names the step that follows it. */
static int64_t run(struct State *s) {
    for (;;) {
        int32_t status = ORES_SOURCE_AWAIT_READY;
        switch (s->at) {
        case 0:
            s->gate = new_channel(4, &number);
            s->never = new_channel(1, &number);
            s->futures = new_channel(1, &future);
            s->channels = new_channel(1, &channel);
            s->got = new_channel(1, &number);
            /* A watch of one Future ends with it, and leaves the result for somebody to await. */
            s->first = start(reader, reader_resume, &s->gate, 1);
            s->watch = watch(NULL, s->first);
            require(state_of(s->first) == ATTO_SOURCE_FUTURE_RUNS && state_of(s->watch) == ATTO_SOURCE_FUTURE_RUNS);
            require(try_write(s->gate, 20) == ORES_SOURCE_TRY_WRITE_ACCEPTED);
            status = ores_source_cli_task_await(s->watch, s->at = 1);
            break;
        case 1:
            require(result() == 0 && state_of(s->first) == ATTO_SOURCE_FUTURE_GAVE_A_VALUE);
            require(ores_source_cli_task_await(s->first, 2) == ORES_SOURCE_AWAIT_READY && result() == 20);
            /* A watch of several ends with the first failure. The others go on. */
            s->failed = start(failing, reader_resume, &s->gate, 1);
            s->second = start(reader, reader_resume, &s->gate, 1);
            {
                int64_t both[] = {s->second, s->failed};
                const OresSourceValueAccessV2 pair = {both, pair_size, pair_get, NULL, NULL};
                s->watch = watch(&pair, 1);
            }
            status = ores_source_cli_task_await(s->watch, s->at = 2);
            break;
        case 2:
            require(result() == 0 && state_of(s->failed) == ATTO_SOURCE_FUTURE_FAILED);
            require(state_of(s->second) == ATTO_SOURCE_FUTURE_RUNS);
            {
                /* The failure is still there for whoever awaits it. */
                int64_t value = 0;
                OresSourceErrorV1 error = {0};
                require(ores_source_cli_task_await(s->failed, 3) == ORES_SOURCE_AWAIT_READY);
                require(ores_source_cli_task_result_v2(NULL, &value, &error) != ORES_SOURCE_OP_OK);
            }
            require(ores_source_cli_task_cancel(s->second) == ORES_SOURCE_OP_OK);
            status = ores_source_cli_task_await(watch(NULL, s->second), s->at = 3);
            break;
        case 3:
            require(result() == 0 && state_of(s->second) == ATTO_SOURCE_FUTURE_WAS_CANCELLED);
            s->second = start(gives_up, reader_resume, &s->never, 1);
            status = ores_source_cli_task_await(watch(NULL, s->second), s->at = 4);
            break;
        case 4:
            require(result() == 0 && state_of(s->second) == ATTO_SOURCE_FUTURE_WAS_CANCELLED);
            /* A Future goes to a task, which is cancelled while it has it. */
            s->first = start(reader, reader_resume, &s->gate, 1);
            require(try_write(s->futures, s->first) == ORES_SOURCE_TRY_WRITE_ACCEPTED);
            {
                const int64_t uses[] = {s->futures, s->got, s->never};
                s->observer = start(observer, observer_resume, uses, 3);
            }
            status = ores_source_cli_channel_read_v2(s->got, s->at = 5);
            break;
        case 5: {
            int64_t unused = 0;
            require(read_result() == 1);
            require(atto_source_future_state_v1(s->first, &unused) == ORES_SOURCE_OP_DENIED);
            require(atto_source_future_watch_v1(NULL, s->first, &unused) == ORES_SOURCE_OP_DENIED);
            require(ores_source_cli_task_cancel(s->observer) == ORES_SOURCE_OP_OK);
            status = ores_source_cli_task_await(watch(NULL, s->observer), s->at = 6);
            break;
        }
        case 6:
            /* It came back, and nothing has happened to it. */
            require(result() == 0 && state_of(s->first) == ATTO_SOURCE_FUTURE_RUNS);
            require(try_write(s->gate, 30) == ORES_SOURCE_TRY_WRITE_ACCEPTED);
            status = ores_source_cli_task_await(s->first, s->at = 7);
            break;
        case 7:
            require(result() == 30);
            /* A channel without room takes a value only for a reader that waits. */
            s->narrow = new_channel(0, &number);
            require(try_write(s->narrow, 1) == ORES_SOURCE_TRY_WRITE_FULL);
            s->first = start(reader, reader_resume, &s->narrow, 1);
            status = ores_source_cli_channel_write_v2(s->narrow, 40, NULL, s->at = 8);
            break;
        case 8:
            require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_OK);
            require(try_write(s->narrow, 2) == ORES_SOURCE_TRY_WRITE_FULL);
            status = ores_source_cli_task_await(s->first, s->at = 9);
            break;
        case 9:
            require(result() == 40);
            /* A channel goes on after the task that made it, as long as somebody has it. */
            status = ores_source_cli_task_await(start(maker, reader_resume, &s->channels, 1), s->at = 10);
            break;
        case 10:
            require(result() == 0);
            status = ores_source_cli_channel_read_v2(s->channels, s->at = 11);
            break;
        case 11:
            s->received = read_result();
            require(closed(s->received) == 0);
            require(ores_source_cli_channel_close_v2(s->received) == ORES_SOURCE_OP_OK && closed(s->received) == 1);
            status = ores_source_cli_channel_read_v2(s->received, s->at = 12);
            break;
        case 12: {
            int64_t unused = 0;
            require(read_result() == 7);
            require(atto_source_channel_is_closed_v1(s->received + 1000, &unused) == ORES_SOURCE_OP_DENIED);
            return ORES_SOURCE_ROOT_COMPLETED;
        }
        default:
            abort();
        }
        if (status == ORES_SOURCE_AWAIT_PARKED)
            return ORES_SOURCE_ROOT_SUSPENDED;
        require(status == ORES_SOURCE_AWAIT_READY);
    }
}
int64_t oreslang_source_main_init(OresSourceRootContextV1 *root) { return run(storage(root)); }
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *root, int64_t pc) {
    require(storage(root)->at == pc);
    return run(storage(root));
}
void oreslang_source_main_retire(OresSourceRootContextV1 *root) { require(root); }
