#pragma once
#include "oreslang/runtime/SourceActorBootstrap.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { ORES_SOURCE_ACTOR_STRING_MAX_BYTES = 8192 };

int ores_source_actor_string_valid_utf8(const char* bytes, size_t size);

/* Trusted transport adapter for a synchronous String DATA turn. The caller's
 * byte span is copied, checked and retired inside this call. It is never put
 * into a frame as a pointer, passed to the guest or reused across actors.
 * On denied admission or String region failure, *out is unchanged. */
int oreslang_source_actor_frame_invoke_string(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
    OresNativeActorLogicalFramesV1* frames, OresActorI64Heap* heap,
    OresActorTurn turn, OresSourceActorMessage receive,
    const char* bytes, size_t size, int64_t* out);

#ifdef __cplusplus
}
#endif
