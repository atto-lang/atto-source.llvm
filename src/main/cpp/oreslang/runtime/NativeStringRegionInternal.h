#ifndef ORESLANG_NATIVE_STRING_REGION_INTERNAL_H
#define ORESLANG_NATIVE_STRING_REGION_INTERNAL_H
/* Compiler/runtime-private helper surface. Never expose raw String bytes to
 * guest code, actors, FFI or an independently scheduled worker. Both helpers
 * require the caller to run on the same invocation-owned String region.
 */
#include <stddef.h>
#include <stdint.h>
#include "AttoRegionMemoryV1.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Copies a runtime-owned byte span into the active String region. */
int64_t ores_string_region_owned_copy(const char* data, size_t size);

typedef enum {
    ORES_STRING_VIEWS_OK = 0,
    ORES_STRING_VIEWS_LIMIT = 1,
    ORES_STRING_VIEWS_NO_MEMORY = 2
} OresStringViewsStatus;
/* A returned view may only be inspected synchronously while the current
 * String region remains active and unmodified by independent threads.
 * Invalid handles poison the region and return 0.
 */
int ores_string_region_view(int64_t handle, const char **bytes, size_t *length);
// Trusted invocation-owned no-output region. Detach owns every published
// span, preserving handle indices; attach moves onto the continuation carrier.
typedef struct OresDetachedStringRegion OresDetachedStringRegion;
/* Starts a region without output whose storage is in `memory`, which must
 * outlive it, also while it is detached. NULL means malloc. */
int64_t ores_string_region_begin_in(const AttoRegionMemoryV1* memory);
/* Copies every span the region only borrows, which detach needs. Returns 0,
 * with the region still attached, when there is no room or it has failed. */
int ores_string_region_own_spans(void);
OresDetachedStringRegion* ores_string_region_detach(size_t max_bytes, size_t max_handles);
int ores_string_region_attach(OresDetachedStringRegion** detached);
void ores_string_region_detached_destroy(OresDetachedStringRegion* detached);
// Bounded root request scratch. Only no-output regions may enter scratch.
// Each scope uses a new generation; discarded handles cannot alias later data.
int ores_string_region_scratch_begin(void);
int ores_string_region_scratch_end(void);
typedef struct OresDetachedStringScratch OresDetachedStringScratch;
int ores_string_region_scratch_detach(OresDetachedStringScratch** out);
int ores_string_region_scratch_attach(OresDetachedStringScratch** scratch);
void ores_string_region_scratch_drop(OresDetachedStringScratch* scratch);
/* Atomically append n non-owning slices of one live String. All bounds,
 * byte/count budgets, and backing metadata allocation are validated BEFORE
 * any new handle is published. On nonzero status out_handles[] and visible
 * String region entries are unchanged. Invalid authority is fatal.
 */
OresStringViewsStatus ores_string_region_publish_views(
    int64_t source, const size_t starts[], const size_t lengths[],
    size_t count, int64_t out_handles[]);
#ifdef __cplusplus
}
#endif
#endif
