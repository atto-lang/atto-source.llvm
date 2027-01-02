#ifndef ORES_NATIVE_SOURCE_ACTOR_REPLY_V1_H
#define ORES_NATIVE_SOURCE_ACTOR_REPLY_V1_H
#include "NativeSourceRootV1.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Closed native value shapes are compiler-owned descriptors. Flat records
 * have at most 16 scalar fields; masks mark String and bool fields. Further
 * recursive nominal/array/sum shapes require an additive checked transfer ABI. */
enum {
    ORES_SOURCE_VALUE_INT = 1, ORES_SOURCE_VALUE_BOOL = 2, ORES_SOURCE_VALUE_STRING = 3,
    ORES_SOURCE_VALUE_RECORD = 4, ORES_SOURCE_VALUE_VOID = 5,
    ORES_SOURCE_ACTOR_ABI_V1 = 1,
    ORES_SOURCE_REQUEST_SEND_ERROR = 1, ORES_SOURCE_REQUEST_REPLY_ERROR = 2,
    ORES_SOURCE_REQUEST_ERR = 0, ORES_SOURCE_REQUEST_OK = 1
};
typedef struct {
    int64_t schema;
    uint64_t fields, text_mask, bool_mask;
    uint32_t kind, reserved;
} OresSourceValueShapeV1;
typedef struct {
    int64_t kind, value, error_phase;
    OresSourceErrorV1 error;
} OresSourceRequestReceiptV1;
typedef struct OresSourceGenericActorContextV1 OresSourceGenericActorContextV1;
typedef int64_t (*OresSourceGenericActorInitV1)(OresSourceGenericActorContextV1*, const int64_t*, uint64_t);
typedef int64_t (*OresSourceGenericActorReceiveV1)(OresSourceGenericActorContextV1*, int64_t mail, int64_t payload, int64_t* unary_result);
typedef int64_t (*OresSourceGenericActorResumeV1)(OresSourceGenericActorContextV1*, int64_t pc, int64_t mail, int64_t* unary_result);
typedef void (*OresSourceGenericActorRetireV1)(OresSourceGenericActorContextV1*);
typedef struct {
    uint32_t abi_version, struct_size;
    const char* name_utf8;
    uint64_t name_bytes;
    OresSourceValueShapeV1 payload, reply;
    uint32_t unary, serial;
    uint64_t init_arity;
    OresSourceGenericActorInitV1 init;
    OresSourceGenericActorReceiveV1 receive;
    OresSourceGenericActorResumeV1 resume;
    OresSourceGenericActorRetireV1 retire;
} OresSourceGenericActorDescriptorV1;
uint64_t oreslang_source_actor_count_v1(void);
int32_t oreslang_source_actor_descriptor_v1(uint64_t index, uint64_t out_size, OresSourceGenericActorDescriptorV1* out);
/* Spawn is immediately ready for stateless, no-init descriptors. Nontrivial
 * actor initialization needs its own checked scheduling/ready transition. */
int32_t ores_source_cli_actor_spawn(uint64_t descriptor, const int64_t* arguments, uint64_t count, int64_t* out);
/* Explicit runtime-authenticated workers supervisor under the process root. */
int32_t ores_source_cli_actor_spawn_under_workers_v1(uint64_t descriptor, const int64_t* arguments, uint64_t count, int64_t* out);
int32_t ores_source_cli_actor_ask(int64_t actor, int64_t payload, int64_t ms, int64_t* out_future);
int32_t ores_source_cli_actor_request(int64_t actor, int64_t payload, int64_t* out_future);
int32_t ores_source_cli_actor_stage_reply(int64_t mail, int64_t reply, OresSourceErrorV1* error);
int32_t ores_source_cli_actor_await_request(int64_t future, int64_t pc);
int32_t ores_source_cli_actor_request_result(OresSourceRequestReceiptV1* out);
int32_t ores_source_cli_actor_stop(int64_t actor);
int32_t ores_source_cli_actor_await_done(int64_t actor, int64_t pc);
int32_t ores_source_cli_actor_done_result(void);
/* Each task is admitted through the root's existing TASK lane. Captures are
 * bounded compiler-checked values; ActorRef masks validate scoped authority,
 * text masks snapshot Sendable UTF-8 into task-owned storage. */
typedef struct OresSourceTaskContextV1 OresSourceTaskContextV1;
typedef int64_t (*OresSourceTaskInitV1)(OresSourceTaskContextV1*, int64_t* result);
typedef int64_t (*OresSourceTaskResumeV1)(OresSourceTaskContextV1*, int64_t pc, int64_t* result);
typedef void (*OresSourceTaskRetireV1)(OresSourceTaskContextV1*);
int32_t ores_source_cli_task_spawn(OresSourceTaskInitV1 init, OresSourceTaskResumeV1 resume,
    OresSourceTaskRetireV1 retire, const int64_t* captures, uint64_t count,
    uint64_t actor_mask, uint64_t text_mask, const OresSourceValueShapeV1* result_shape,
    int64_t* out_future);
int32_t ores_source_cli_task_storage(OresSourceTaskContextV1*, uint64_t bytes, uint64_t alignment, void** out);
int32_t ores_source_cli_task_capture(OresSourceTaskContextV1*, uint64_t index, int64_t* out);
int32_t ores_source_cli_task_await(int64_t future, int64_t pc);
int32_t ores_source_cli_task_result(int64_t* out, OresSourceErrorV1* error);
#ifdef __cplusplus
}
static_assert(sizeof(OresSourceValueShapeV1) == 40, "source shape ABI");
static_assert(sizeof(OresSourceRequestReceiptV1) == 40, "request receipt ABI");
static_assert(sizeof(OresSourceGenericActorDescriptorV1) == 152, "generic actor descriptor ABI");
#else
_Static_assert(sizeof(OresSourceValueShapeV1) == 40, "source shape ABI");
_Static_assert(sizeof(OresSourceRequestReceiptV1) == 40, "request receipt ABI");
_Static_assert(sizeof(OresSourceGenericActorDescriptorV1) == 152, "generic actor descriptor ABI");
#endif
#endif
