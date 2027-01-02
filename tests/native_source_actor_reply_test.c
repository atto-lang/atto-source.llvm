/* Native ABI control for scheduler-owned request and TASK continuation turns. */
#include "oreslang/runtime/NativeSourceActorReplyV1.h"
#include "oreslang/runtime/NativeRecordRegion.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#define require(value) do { if (!(value)) abort(); } while (0)
static const OresSourceValueShapeV1 request_shape = { 81, 2, 0, 0, ORES_SOURCE_VALUE_RECORD, 0 };
static const OresSourceValueShapeV1 reply_shape = { 0, 0, 0, 0, ORES_SOURCE_VALUE_INT, 0 };
static atomic_int task_admissions;
static int64_t payload(int64_t value, int64_t mode) {
    const int64_t values[] = {value, mode};
    int64_t result = ores_record_new(81, 2, values);
    require(result > 0);
    return result;
}
static int64_t unary(OresSourceGenericActorContextV1 *context, int64_t mail, int64_t record, int64_t *out) {
    require(context && mail && ores_record_check_shape(record, 81, 2) == 0);
    OresSourceErrorV1 error = {0};
    require(ores_source_cli_actor_stage_reply(mail, 7, &error) == ORES_SOURCE_OP_DENIED);
    *out = ores_record_get(record, 81, 0) + 1;
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t ordinary(OresSourceGenericActorContextV1 *context, int64_t mail, int64_t record, int64_t *out) {
    require(context && out && ores_record_check_shape(record, 81, 2) == 0);
    int64_t mode = ores_record_get(record, 81, 1);
    OresSourceErrorV1 error = {0};
    if (mode == 1)
        return ORES_SOURCE_ROOT_COMPLETED; /* omitted reply */
    require(ores_source_cli_actor_stage_reply(mail + 1, 666, &error) == ORES_SOURCE_OP_DENIED);
    require(ores_source_cli_actor_stage_reply(mail, ores_record_get(record, 81, 0) * 2, &error) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_actor_stage_reply(mail, 666, &error) == ORES_SOURCE_OP_ERROR && error.code != 0);
    return mode == 2 ? ORES_SOURCE_ROOT_FAILED : ORES_SOURCE_ROOT_COMPLETED;
}
uint64_t oreslang_source_actor_count_v1(void) { return 2; }
int32_t oreslang_source_actor_descriptor_v1(uint64_t index, uint64_t size, OresSourceGenericActorDescriptorV1 *out) {
    if (index > 1 || size != sizeof(*out) || !out)
        return 0;
    *out = (OresSourceGenericActorDescriptorV1){ ORES_SOURCE_ACTOR_ABI_V1, sizeof(*out), index ? "Ordinary" : "Unary",
        index ? 8u : 5u, request_shape, reply_shape, !index, !!index, 0, NULL,
        index ? ordinary : unary, NULL, NULL };
    return 1;
}
struct TaskState { int64_t future; };
static struct TaskState *task_storage(OresSourceTaskContextV1 *task) {
    struct TaskState *state = NULL;
    require(ores_source_cli_task_storage(task, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int64_t task_finish(OresSourceTaskContextV1 *task, int64_t *out) {
    require(task_storage(task)->future);
    OresSourceRequestReceiptV1 receipt = {0};
    require(ores_source_cli_actor_request_result(&receipt) == ORES_SOURCE_OP_OK && receipt.kind == ORES_SOURCE_REQUEST_OK);
    *out = receipt.value;
    require(ores_source_cli_actor_request_result(&receipt) == ORES_SOURCE_OP_DENIED);
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t task_init(OresSourceTaskContextV1 *task, int64_t *out) {
    atomic_fetch_add(&task_admissions, 1);
    int64_t actor = 0, value = 0;
    require(ores_source_cli_task_capture(task, 0, &actor) == ORES_SOURCE_OP_OK && actor);
    require(ores_source_cli_task_capture(task, 1, &value) == ORES_SOURCE_OP_OK);
    struct TaskState *state = task_storage(task);
    require(ores_source_cli_actor_request(actor, payload(value, 0), &state->future) == ORES_SOURCE_OP_OK);
    const int status = ores_source_cli_actor_await_request(state->future, 1);
    if (status == ORES_SOURCE_AWAIT_PARKED)
        return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return task_finish(task, out);
}
static int64_t task_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    require(pc == 1);
    return task_finish(task, out);
}
static void task_retire(OresSourceTaskContextV1 *task) { require(task_storage(task)->future); }
struct State { int64_t unary, ordinary, futures[5], tasks[2]; int step; };
static struct State *storage(OresSourceRootContextV1 *context) {
    struct State *state = NULL;
    require(ores_source_root_storage(context, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int64_t next(OresSourceRootContextV1 *root);
static int64_t consumed(OresSourceRootContextV1 *root) {
    struct State *state = storage(root);
    int step = state->step;
    if (step < 5) {
        OresSourceRequestReceiptV1 receipt = {0};
        require(ores_source_cli_actor_request_result(&receipt) == ORES_SOURCE_OP_OK);
        if (step < 2)
            require(receipt.kind == ORES_SOURCE_REQUEST_OK && receipt.value == 42);
        else
            require(receipt.kind == ORES_SOURCE_REQUEST_ERR && receipt.error_phase ==
                (step == 4 ? ORES_SOURCE_REQUEST_SEND_ERROR : ORES_SOURCE_REQUEST_REPLY_ERROR) && receipt.error.code && receipt.error.message);
        require(ores_source_cli_actor_request_result(&receipt) == ORES_SOURCE_OP_DENIED);
    } else if (step < 7) {
        int64_t result = 0;
        OresSourceErrorV1 error = {0};
        require(ores_source_cli_task_result(&result, &error) == ORES_SOURCE_OP_OK && result == (step == 5 ? 20 : 22));
    } else
        require(ores_source_cli_actor_done_result() == ORES_SOURCE_OP_OK);
    ++state->step;
    return next(root);
}
static int64_t next(OresSourceRootContextV1 *root) {
    struct State *state = storage(root);
    if (state->step == 9) {
        require(atomic_load(&task_admissions) == 2);
        return ORES_SOURCE_ROOT_COMPLETED;
    }
    if (state->step == 4) {
        require(ores_source_cli_actor_stop(state->ordinary) == ORES_SOURCE_OP_OK);
        require(ores_source_cli_actor_request(state->ordinary, payload(123, 0), &state->futures[4]) == ORES_SOURCE_OP_OK);
    }
    if (state->step == 7)
        require(ores_source_cli_actor_stop(state->unary) == ORES_SOURCE_OP_OK);
    int status;
    if (state->step < 5)
        status = ores_source_cli_actor_await_request(state->futures[state->step], state->step + 1);
    else if (state->step < 7)
        status = ores_source_cli_task_await(state->tasks[state->step - 5], state->step + 1);
    else
        status = ores_source_cli_actor_await_done(state->step == 7 ? state->unary : state->ordinary, state->step + 1);
    if (status == ORES_SOURCE_AWAIT_PARKED)
        return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return consumed(root);
}
int64_t oreslang_source_main_init(OresSourceRootContextV1 *root) {
    struct State *state = storage(root);
    require(ores_source_cli_actor_spawn(0, NULL, 0, &state->unary) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_actor_spawn(1, NULL, 0, &state->ordinary) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_actor_request(state->unary, payload(41, 0), &state->futures[0]) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_actor_request(state->ordinary, payload(21, 0), &state->futures[1]) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_actor_request(state->ordinary, payload(0, 1), &state->futures[2]) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_actor_request(state->ordinary, payload(0, 2), &state->futures[3]) == ORES_SOURCE_OP_OK);
    int64_t captures[] = {state->unary, 19};
    require(ores_source_cli_task_spawn(task_init, task_resume, task_retire, captures, 2, 1, 0, &reply_shape,
                                        &state->tasks[0]) == ORES_SOURCE_OP_OK);
    captures[1] = 21;
    require(ores_source_cli_task_spawn(task_init, task_resume, task_retire, captures, 2, 1, 0, &reply_shape,
                                        &state->tasks[1]) == ORES_SOURCE_OP_OK);
    require(atomic_load(&task_admissions) == 0); /* independent scheduler admissions, never caller inline */
    return next(root);
}
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *root, int64_t pc) {
    require(pc == storage(root)->step + 1);
    return consumed(root);
}
void oreslang_source_main_retire(OresSourceRootContextV1 *root) { require(storage(root)->step == 9); }
