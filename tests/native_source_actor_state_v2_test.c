#include "oreslang/runtime/NativeSourceMixedSelectV2.h"
#include "oreslang/runtime/NativeRecordRegion.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include <stdatomic.h>
#include <stdlib.h>
#define require(value) do { if (!(value)) abort(); } while (0)
static const OresSourceValueNodeV2 ints[] = {{ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0}};
static const OresSourceValueNodeV2 options[] = {{ORES_SOURCE_VALUE_OPTION, 0, 42, 0, 1, 0}, {ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0}};
static const uint64_t edges[] = {1};
static const OresSourceValueLayoutV2 integer = {ints, 1, NULL, 0, 0};
static const OresSourceValueLayoutV2 optional = {options, 2, edges, 1, 0};
static const OresSourceActorProtocolV2 protocols[] = {{{ints, 1, NULL, 0, 0}, {options, 2, edges, 1, 0}}};
static atomic_int initialized, retired;
static int64_t *actor_storage(OresSourceGenericActorContextV1 *actor) {
    int64_t *state = NULL;
    require(ores_source_cli_actor_storage_v2(actor, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int32_t prepare(OresSourceGenericActorContextV1 *actor, OresSourceValueAccessV2 *access) {
    require(actor_storage(actor));
    *access = (OresSourceValueAccessV2){0};
    return ORES_SOURCE_OP_OK;
}
static int64_t init(OresSourceGenericActorContextV1 *actor, const int64_t *args, uint64_t count) {
    require(count == 1 && args[0] == 40);
    *actor_storage(actor) = args[0];
    atomic_fetch_add(&initialized, 1);
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t receive(OresSourceGenericActorContextV1 *actor, int64_t mail, uint64_t protocol, int64_t payload, int64_t *out) {
    require(protocol == 0 && mail && out);
    int64_t *counter = actor_storage(actor);
    *counter += payload;
    const int64_t fields[] = {1, *counter};
    const int64_t value = ores_record_new(42, 2, fields);
    OresSourceErrorV1 error = {0};
    require(value && ores_source_cli_actor_stage_reply_v2(mail, value, &error) == ORES_SOURCE_OP_OK);
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t retire_actor(OresSourceGenericActorContextV1 *actor, int32_t ready) {
    require(ready == 1 && *actor_storage(actor) == 43);
    atomic_fetch_add(&retired, 1);
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int32_t scratch(OresSourceGenericActorContextV1 *actor) { return actor ? 1 : 0; }
uint64_t oreslang_source_actor_count_v2(void) { return 1; }
int32_t oreslang_source_actor_descriptor_v2(uint64_t index, uint64_t size, OresSourceGenericActorDescriptorV2 *out) {
    if (index || size != sizeof(*out) || !out) return 0;
    *out = (OresSourceGenericActorDescriptorV2){ ORES_SOURCE_ACTOR_ABI_V2, sizeof(*out), "Counter", 7,
        protocols, 1, &integer, 1, 0, 1, {0,0}, prepare, init, receive, retire_actor, scratch, scratch };
    return 1;
}
static int64_t unwrap(int64_t option) {
    require(ores_record_check_shape(option, 42, 2) == 0 && ores_record_get(option, 42, 0) == 1);
    return ores_record_get(option, 42, 1);
}
struct TaskState { int64_t actor, channel, future, value; };
static struct TaskState *task_storage(OresSourceTaskContextV1 *task) {
    struct TaskState *state = NULL;
    require(ores_source_cli_task_storage(task, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int32_t task_prepare(OresSourceTaskContextV1 *task, OresSourceValueAccessV2 *out) {
    require(task_storage(task));
    *out = (OresSourceValueAccessV2){0};
    return ORES_SOURCE_OP_OK;
}
static int64_t task_return(OresSourceTaskContextV1 *task, int64_t *out) {
    require(ores_source_cli_channel_write_result_v2() == ORES_SOURCE_OP_OK);
    *out = task_storage(task)->value;
    return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t task_reply(OresSourceTaskContextV1 *task, int64_t *out) {
    struct TaskState *state = task_storage(task);
    OresSourceRequestReceiptV1 receipt = {0};
    require(ores_source_cli_actor_request_result_v2(NULL, &receipt) == ORES_SOURCE_OP_OK && receipt.kind == ORES_SOURCE_REQUEST_OK);
    state->value = unwrap(receipt.value);
    const int status = ores_source_cli_channel_write_v2(state->channel, receipt.value, NULL, 2);
    if (status == ORES_SOURCE_AWAIT_PARKED) return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return task_return(task, out);
}
static int64_t task_init(OresSourceTaskContextV1 *task, int64_t *out) {
    struct TaskState *state = task_storage(task);
    require(ores_source_cli_task_capture(task, 0, &state->actor) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_capture(task, 1, &state->channel) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_task_scratch_begin_v2(task) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_actor_request_v2(state->actor, 0, 2, NULL, &state->future) == ORES_SOURCE_OP_OK);
    const int status = ores_source_cli_actor_await_request(state->future, 1);
    if (status == ORES_SOURCE_AWAIT_PARKED) return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return task_reply(task, out);
}
static int64_t task_resume(OresSourceTaskContextV1 *task, int64_t pc, int64_t *out) {
    return pc == 1 ? task_reply(task, out) : task_return(task, out);
}
static void task_retire(OresSourceTaskContextV1 *task) { require(ores_source_cli_task_scratch_end_v2(task) == ORES_SOURCE_OP_OK); }
struct RootState { int64_t actor, channel, task, future; int step; };
static struct RootState *storage(OresSourceRootContextV1 *root) {
    struct RootState *state = NULL;
    require(ores_source_root_storage(root, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int64_t next(OresSourceRootContextV1 *root);
static int64_t consumed(OresSourceRootContextV1 *root) {
    struct RootState *state = storage(root);
    OresSourceErrorV1 error = {0};
    if (state->step == 0) {
        require(ores_source_cli_actor_spawn_result_v2(&state->actor, &error) == ORES_SOURCE_OP_OK && atomic_load(&initialized) == 1);
        require(ores_source_cli_channel_new_v2(1, &optional, &state->channel) == ORES_SOURCE_OP_OK);
        const int64_t captures[] = {state->actor, state->channel};
        require(ores_source_cli_task_spawn_v2(task_prepare, task_init, task_resume, task_retire,
            captures, 2, 1, 0, 2, &integer, &state->task) == ORES_SOURCE_OP_OK);
    } else if (state->step == 1 || state->step == 2) {
        OresSourceMixedReceiptV2 receipt = {0};
        require(ores_source_cli_select_mixed_result_v2(NULL, &receipt) == ORES_SOURCE_OP_OK && receipt.status == ORES_SOURCE_SELECT_VALUE);
        if (state->step == 1) require(receipt.kind == ORES_SOURCE_SELECT_CHANNEL && unwrap(receipt.value) == 42);
        else require(receipt.kind == ORES_SOURCE_SELECT_TASK && receipt.value == 42);
    } else if (state->step == 3) {
        OresSourceRequestReceiptV1 receipt = {0};
        require(ores_source_cli_actor_request_result_v2(NULL, &receipt) == ORES_SOURCE_OP_OK && receipt.kind == ORES_SOURCE_REQUEST_OK && unwrap(receipt.value) == 43);
        require(ores_source_cli_actor_stop(state->actor) == ORES_SOURCE_OP_OK);
    } else {
        require(ores_source_cli_actor_done_result() == ORES_SOURCE_OP_OK && atomic_load(&retired) == 1);
    }
    ++state->step;
    return next(root);
}
static int64_t next(OresSourceRootContextV1 *root) {
    struct RootState *state = storage(root);
    int status = 0;
    if (state->step == 0) status = ores_source_cli_actor_await_spawn_v2(state->actor, 1);
    else if (state->step == 1) {
        const OresSourceSelectArmV2 arms[] = {{ORES_SOURCE_SELECT_CHANNEL, state->channel}, {ORES_SOURCE_SELECT_TASK, state->task}};
        status = ores_source_cli_select_mixed_v2(arms, 2, 0, 2);
    } else if (state->step == 2) {
        const OresSourceSelectArmV2 arm = {ORES_SOURCE_SELECT_TASK, state->task};
        status = ores_source_cli_select_mixed_v2(&arm, 1, 0, 3);
    } else if (state->step == 3) {
        require(ores_source_cli_actor_request_v2(state->actor, 0, 1, NULL, &state->future) == ORES_SOURCE_OP_OK);
        status = ores_source_cli_actor_await_request(state->future, 4);
    } else if (state->step == 4) status = ores_source_cli_actor_await_done(state->actor, 5);
    else return ORES_SOURCE_ROOT_COMPLETED;
    if (status == ORES_SOURCE_AWAIT_PARKED) return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    return consumed(root);
}
int64_t oreslang_source_main_init(OresSourceRootContextV1 *root) {
    struct RootState *state = storage(root);
    const int64_t argument = 40;
    require(ores_source_cli_actor_spawn_v2(0, &argument, 1, NULL, &state->actor) == ORES_SOURCE_OP_OK);
    return next(root);
}
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *root, int64_t pc) {
    require(pc == storage(root)->step + 1);
    return consumed(root);
}
void oreslang_source_main_retire(OresSourceRootContextV1 *root) { require(storage(root)->step == 5); }
