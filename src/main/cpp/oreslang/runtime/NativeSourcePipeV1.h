#ifndef ORES_NATIVE_SOURCE_PIPE_V1_H
#define ORES_NATIVE_SOURCE_PIPE_V1_H
#include "NativeSourceMixedSelectV2.h"
#ifdef __cplusplus
extern "C" {
#endif
enum { ORES_SOURCE_PIPE_ACTOR_ABI_V1 = 1 };
/* Separate typed emitting-stage inventory. Unary request service descriptors
 * coexist in the ordinary V2 inventory. No stage executes on the graph owner
 * lane. Each serial stage owns one retained invocation and its continuation. */
typedef int64_t (*OresSourcePipeReceiveV1)(OresSourceGenericActorContextV1*, int64_t mail, int64_t payload);
typedef int64_t (*OresSourcePipeResumeV1)(OresSourceGenericActorContextV1*, int64_t mail, int64_t resume_pc);
typedef void (*OresSourcePipeCancelV1)(OresSourceGenericActorContextV1*, int64_t mail);
typedef struct {
    uint32_t abi_version, struct_size;
    const char *name_utf8;
    uint64_t name_bytes;
    OresSourceValueLayoutV2 input, output;
    const OresSourceValueLayoutV2 *init_shapes;
    uint64_t init_count, init_actor_mask;
    OresSourceActorPrepareV2 prepare;
    OresSourceGenericActorInitV1 init;
    OresSourcePipeReceiveV1 receive;
    OresSourcePipeResumeV1 resume;
    OresSourcePipeCancelV1 cancel;
    OresSourceActorRetireV2 retire;
    OresSourceActorScratchV2 scratch_begin, scratch_end;
} OresSourcePipeActorDescriptorV1;
uint64_t oreslang_source_pipe_actor_count_v1(void);
int32_t oreslang_source_pipe_actor_descriptor_v1(uint64_t index, uint64_t out_size, OresSourcePipeActorDescriptorV1*);
/* Spawn admits initialization asynchronously on the stage lane. The typed
 * graph cannot admit DATA until all stage Ready receipts have committed. */
int32_t ores_source_cli_pipe_spawn(uint64_t descriptor, const int64_t* args, uint64_t count,
    const OresSourceValueAccessV2* access, uint64_t mailbox_capacity, int64_t* out_actor);
int32_t ores_source_cli_pipe_spawn_under_workers_v1(uint64_t descriptor, const int64_t* args, uint64_t count,
    const OresSourceValueAccessV2* access, uint64_t mailbox_capacity, int64_t* out_actor);
/* The verified source graph is linear: stdin String stream, stages in
 * source order, stdout String sink. Edge capacities count stage_count+1;
 * source and sink edges default to one, explicitly buffered edges are
 * checked against runtime quota. Setup validates exact type shape agreement. */
int32_t ores_source_cli_pipe_open(int64_t stream, const int64_t* actors, uint64_t stage_count,
    const uint64_t* edge_capacities, uint64_t capacity_count, int64_t* out_graph, OresSourceErrorV1* error);
int32_t ores_source_cli_pipe_await_done(int64_t graph, int64_t pc);
int32_t ores_source_cli_pipe_done_result(OresSourceErrorV1* error);
/* Emission commits one owned value to the next bounded edge or parks this
 * exact receive invocation. Backpressure resumes on the existing actor lane.
 * Service requests reuse actor_request_v2/await_request/request_result_v2;
 * stage callers are authenticated by their own ActorRef and invocation. */
int32_t ores_source_cli_pipe_emit(int64_t mail, int64_t value, int64_t pc);
int32_t ores_source_cli_pipe_emit_result(void);
#ifdef __cplusplus
}
static_assert(sizeof(OresSourcePipeActorDescriptorV1) == 192, "pipe stage descriptor ABI");
#else
_Static_assert(sizeof(OresSourcePipeActorDescriptorV1) == 192, "pipe stage descriptor ABI");
#endif
#endif
