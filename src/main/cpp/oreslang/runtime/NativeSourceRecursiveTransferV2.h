#ifndef ORES_NATIVE_SOURCE_RECURSIVE_TRANSFER_V2_H
#define ORES_NATIVE_SOURCE_RECURSIVE_TRANSFER_V2_H
#include "NativeSourceActorReplyV1.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Frozen compiler-owned acyclic type graph. Record children are in field
 * order, Option child 0 = Some, Result children 0 = Ok/1 = Err. Runtime
 * validates all indices and bounds before traversing checked guest storage. */
enum {
    ORES_SOURCE_VALUE_OPTION = 6,
    ORES_SOURCE_VALUE_RESULT = 7,
    ORES_SOURCE_VALUE_ARRAY = 8,
    ORES_SOURCE_VALUE_BYTES = 9,
    ORES_SOURCE_VALUE_CHANNEL = 10,
    /* An error: a record of its code word, its message and, for a class with fields, a count
     * and then those fields. The upper half of the code word, without bit 61, is the number of
     * the class from 1. Child n-1 is the whole record of class n. An error may hold an error,
     * so this kind may close a cycle too. */
    ORES_SOURCE_VALUE_ERROR = 11,
    /* A function value. Its children are the records it can be, which have different schemas.
     * A function may keep another one of the same type, so this kind may close a cycle. */
    ORES_SOURCE_VALUE_FUNCTION = 12,
    /* A Future. It goes to the task that reads the value, which may await it but
     * only observes it: when that task ends first, the Future goes back. */
    ORES_SOURCE_VALUE_FUTURE = 13,
    ORES_SOURCE_ACTOR_ABI_V2 = 2,
    /* Bits of `serial`. CONVERSES: the actor implements a protocol, so it stops
     * when the task or turn that started it ends. */
    ATTO_SOURCE_ACTOR_SERIAL_V2 = 1,
    ATTO_SOURCE_ACTOR_CONVERSES_V2 = 2
};
typedef struct {
    uint32_t kind, reserved;
    int64_t schema;
    uint64_t child_begin, child_count, writable_fields;
} OresSourceValueNodeV2;
typedef struct {
    const OresSourceValueNodeV2 *nodes;
    uint64_t node_count;
    const uint64_t *edges;
    uint64_t edge_count, root;
} OresSourceValueLayoutV2;
/* Compiler-generated checked array accessors for the current owner's logical
 * array table. The runtime never transfers the array token or context pointer
 * to another owner, and invokes these only within the authenticated turn. */
typedef int32_t (*OresSourceArraySizeV2)(void*, int64_t, int64_t*);
typedef int32_t (*OresSourceArrayGetV2)(void*, int64_t, int64_t, int64_t*);
typedef int32_t (*OresSourceArrayNewV2)(void*, int64_t*);
typedef int32_t (*OresSourceArrayAddV2)(void*, int64_t, int64_t);
typedef struct {
    void *context;
    OresSourceArraySizeV2 size;
    OresSourceArrayGetV2 get;
    OresSourceArrayNewV2 new_array;
    OresSourceArrayAddV2 add;
} OresSourceValueAccessV2;
typedef struct {
    OresSourceValueLayoutV2 payload, reply;
} OresSourceActorProtocolV2;
/* Prepare creates compiler-owned per-incarnation storage/array region before
 * any captured value is materialized. Init/receive/retire callbacks run on the
 * actor's own scheduler lane; runtime holds detached records and Strings. */
typedef int32_t (*OresSourceActorPrepareV2)(OresSourceGenericActorContextV1*, OresSourceValueAccessV2*);
typedef int64_t (*OresSourceActorReceiveV2)(OresSourceGenericActorContextV1*, int64_t mail, uint64_t protocol,
                                         int64_t payload, int64_t* unary_result);
typedef int32_t (*OresSourceActorScratchV2)(OresSourceGenericActorContextV1*);
typedef int64_t (*OresSourceActorRetireV2)(OresSourceGenericActorContextV1*, int32_t initialized);
typedef struct {
    uint32_t abi_version, struct_size;
    const char *name_utf8;
    uint64_t name_bytes;
    const OresSourceActorProtocolV2 *protocols;
    uint64_t protocol_count;
    const OresSourceValueLayoutV2 *init_shapes;
    uint64_t init_count;
    uint32_t unary, serial;
    uint32_t reserved[2];
    OresSourceActorPrepareV2 prepare;
    OresSourceGenericActorInitV1 init;
    OresSourceActorReceiveV2 receive;
    OresSourceActorRetireV2 retire;
    OresSourceActorScratchV2 scratch_begin, scratch_end;
} OresSourceGenericActorDescriptorV2;
uint64_t oreslang_source_actor_count_v2(void);
int32_t oreslang_source_actor_descriptor_v2(uint64_t index, uint64_t out_size, OresSourceGenericActorDescriptorV2*);
int32_t ores_source_cli_actor_spawn_v2(uint64_t descriptor, const int64_t* args, uint64_t count,
                                      const OresSourceValueAccessV2* access, int64_t* out_future);
int32_t ores_source_cli_actor_spawn_under_workers_v2(uint64_t descriptor, const int64_t* args, uint64_t count,
                                      const OresSourceValueAccessV2* access, int64_t* out_future);
int32_t ores_source_cli_actor_await_spawn_v2(int64_t future, int64_t pc);
int32_t ores_source_cli_actor_spawn_result_v2(int64_t* actor, OresSourceErrorV1* error);
/* Like actor_done_result, but a general actor that failed for good throws the
 * cause of its last failure. */
int32_t ores_source_cli_actor_done_result_v2(OresSourceErrorV1* error);
int32_t ores_source_cli_actor_ask_v2(int64_t actor, uint64_t protocol, int64_t payload, int64_t ms,
                                     const OresSourceValueAccessV2 *access, int64_t *out_future);
int32_t ores_source_cli_actor_request_v2(int64_t actor, uint64_t protocol, int64_t payload,
                                        const OresSourceValueAccessV2* access, int64_t* out_future);
int32_t ores_source_cli_actor_stage_reply_v2(int64_t mail, int64_t reply, OresSourceErrorV1* error);
int32_t ores_source_cli_actor_request_result_v2(const OresSourceValueAccessV2* access, OresSourceRequestReceiptV1* out);
int32_t ores_source_cli_actor_storage_v2(OresSourceGenericActorContextV1*, uint64_t bytes, uint64_t alignment, void** out);
/* Runtime begins/ends separate scratch generations for each owned receive.
 * Compiler owns array scratch and explicitly promotes retained values before
 * callback completion; persistent state writes require checked ownership. */
/* v1 stop/await_done/done_result and await_request apply to both inventories. */
/* Tasks can also return recursive Sendable data. Prepare supplies the task's
 * checked array owner before init/captures. Actor/channel masks are scoped
 * capabilities, not payload graph values. */
typedef int32_t (*OresSourceTaskPrepareV2)(OresSourceTaskContextV1*, OresSourceValueAccessV2*);
int32_t ores_source_cli_task_spawn_v2(OresSourceTaskPrepareV2 prepare, OresSourceTaskInitV1 init,
    OresSourceTaskResumeV1 resume, OresSourceTaskRetireV1 retire, const int64_t* captures, uint64_t count,
    uint64_t actor_mask, uint64_t text_mask, uint64_t channel_mask, const OresSourceValueLayoutV2* result_layout,
    int64_t* out_future);
int32_t ores_source_cli_task_spawn_v3(OresSourceTaskPrepareV2 prepare, OresSourceTaskInitV1 init,
                                      OresSourceTaskResumeV1 resume, OresSourceTaskRetireV1 retire,
                                      const int64_t *captures, uint64_t count, uint64_t actor_mask, uint64_t text_mask,
                                      uint64_t channel_mask, uint64_t connection_mask, uint64_t reader_mask,
                                      uint64_t writer_mask, const OresSourceValueLayoutV2 *result_layout,
                                      int64_t *out_future);
int32_t ores_source_cli_task_cancel(int64_t future);
int32_t ores_source_cli_task_discard_result(int64_t future);
int32_t ores_source_cli_task_scope_begin(int64_t* scope);
int32_t ores_source_cli_task_scope_finish(int64_t scope, int64_t pc);
/* The running function returns this task, so its caller's scope takes it over. A
   task that the function did not start stays where it is. */
int32_t ores_source_cli_task_hand_over(int64_t future);
/* The program stores this task in a field, a list or another value. It then belongs to the
   nearest `task scope` block, or else to the running frame, and not to the function that stored it.
   A block waits for it and passes its failure on. Its result can still be awaited afterwards. */
int32_t ores_source_cli_task_keep(int64_t future);
/* A Future of the number 0 that ends when all of `futures` have ended, or as soon as one of them
 * has failed or was cancelled. `futures` is an array of Futures, or one Future without `access`. */
int32_t atto_source_future_watch_v1(const OresSourceValueAccessV2 *access, int64_t futures, int64_t *out_future);
enum {
    ATTO_SOURCE_FUTURE_RUNS = 0,
    ATTO_SOURCE_FUTURE_GAVE_A_VALUE = 1,
    ATTO_SOURCE_FUTURE_FAILED = 2,
    ATTO_SOURCE_FUTURE_WAS_CANCELLED = 3
};
int32_t atto_source_future_state_v1(int64_t future, int64_t *out);
/* The calling task is cancelled, as if its owner had done it. It stops at its next wait. */
int32_t atto_source_task_end_cancelled_v1(void);
/* A `task scope` block. Closing it waits for the children, and cancels them first
   if the body failed. A failed child stops the body on its failure edge. */
int32_t ores_source_cli_task_scope_open(int64_t* scope);
int32_t ores_source_cli_task_scope_close(int64_t scope, int64_t cancel, int64_t pc);
int32_t ores_source_cli_task_scope_result(void);
/* Names the error that nothing in main handled, for the failure report. */
int32_t ores_source_root_uncaught_error(int64_t error, int64_t class_name);
/* Heap frames of recursive suspending functions in the running root or task. */
int32_t ores_source_cli_frame_push(int64_t bytes, int64_t *out);
int32_t ores_source_cli_frame_pop(int64_t bytes, int64_t *out);
/* Asked on every entry of a root or task frame that has cleanup. Bit 0: the frame
   belongs to an actor, whose panics skip cleanup. Bit 1: the frame was cancelled,
   or a failed `task scope` stops its body, and this entry takes the failure edge of its suspension point. */
int32_t ores_source_cli_cleanup_state(void *frame);
/* Around a cleanup of a program that has `task scope` blocks. */
int32_t ores_source_cli_cleanup_running(int64_t begins);
/* A panic ended a cleanup. `error` is an Error record, or zero or less. */
int32_t ores_source_cli_cleanup_failed(int64_t error);
/* `panic! error;`, before the frame fails. An actor keeps the cause. */
int32_t ores_source_cli_panicked(int64_t error);
int32_t ores_source_cli_task_result_v2(const OresSourceValueAccessV2* access, int64_t* out, OresSourceErrorV1* error);
#ifdef __cplusplus
}
static_assert(sizeof(OresSourceValueNodeV2) == 40 && sizeof(OresSourceValueLayoutV2) == 40, "value graph ABI");
static_assert(sizeof(OresSourceValueAccessV2) == 40 && sizeof(OresSourceActorProtocolV2) == 80, "value access ABI");
static_assert(sizeof(OresSourceGenericActorDescriptorV2) == 120, "generic actor v2 descriptor ABI");
#else
_Static_assert(sizeof(OresSourceValueNodeV2) == 40 && sizeof(OresSourceValueLayoutV2) == 40, "value graph ABI");
_Static_assert(sizeof(OresSourceValueAccessV2) == 40 && sizeof(OresSourceActorProtocolV2) == 80, "value access ABI");
_Static_assert(sizeof(OresSourceGenericActorDescriptorV2) == 120, "generic actor v2 descriptor ABI");
#endif
#endif
