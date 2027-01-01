#ifndef ORESLANG_FREESTANDING_SOURCE_ACTOR_H
#define ORESLANG_FREESTANDING_SOURCE_ACTOR_H
#include "oreslang/runtime/SourceActorBootstrap.h"
#include "oreslang/runtime/FreestandingActorKernel.h"
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Trusted bootstrap/test-only snapshots. No actor-private pointers escape. */
typedef struct {
    uint32_t spawned;
    uint32_t retired;
    uint64_t delivered;
    int64_t last_result[ORES_KERNEL_ACTORS];
} OresFreestandingActorStats;
/* Compiler-emitted parameter frame of one handler turn. The hosted runtimes
 * declare the same calls privately. */
int oreslang_source_actor_frame_push(void);
int oreslang_source_actor_frame_store_i64(int64_t value);
int oreslang_source_actor_frame_load_i64(int64_t *out);
int oreslang_source_actor_frame_pop(void);
void oreslang_source_actor_panic(void);
void ores_freestanding_source_stats(OresFreestandingActorStats *out);
#ifdef __cplusplus
}
#endif
#endif
