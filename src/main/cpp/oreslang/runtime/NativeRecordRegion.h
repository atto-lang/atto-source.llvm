#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Compiler-only scalar record storage (immutable by default, or a checked
 * writable-field mask for mutable scalar collection elements).
 * Handles carry invocation generation
 * and slot index, never an address. The synchronous root owns all records;
 * class/array views cannot outlive it. The base synchronous ABI has no
 * tracing collector, per-record free or actor transfer. Detached source
 * root storage uses the separately authenticated holder API below. */
int64_t ores_record_region_begin(void);
int64_t ores_record_region_end(void);
int64_t ores_record_new(int64_t schema, int64_t fields, const int64_t* values);
/* Mutable scalar records use the same stable logical identity. A compiler
 * schema fixes writable field bits; immutable records always have mask zero.
 * No payload address escapes, including when the arena grows. All accesses
 * remain confined to the serialized synchronous invocation owner. */
int64_t ores_record_new_mutable(int64_t schema, int64_t fields,
    const int64_t* values, uint64_t writable_fields);
int64_t ores_record_set(int64_t handle, int64_t schema, int64_t field, int64_t value);
int64_t ores_record_get(int64_t handle, int64_t schema, int64_t field);
int64_t ores_record_check(int64_t handle, int64_t schema);
/* Validate exact nominal shape before inspecting a tagged sum payload. */
int64_t ores_record_check_shape(int64_t handle, int64_t schema, int64_t fields);
/* Runtime-owned detachable source-root region. The root holder's lifetime
 * is serialized by the scheduler, and it may be attached to at most one
 * carrier. A holder can be created, attached and detached on different
 * threads; every record operation runs on the currently attached carrier.
 * Scratch has a fresh nonrecycled generation, preserves read access to the
 * persistent root, and seals persistent record writes until scratch ends.
 * Existing synchronous begin/end APIs remain separate. All holder methods
 * return 1 on success, 0 on rejection. create requires a nonnull, initially
 * null output slot; no output is published on failure. drop takes ownership
 * of a detached holder and scrubs both live regions, including poisoned
 * scratch after cancellation. The trusted scheduler guarantees no future
 * use of a dropped holder and never races holder destruction with new attach.
 * scratch_end always retires active scratch; a poisoned scratch returns 0. */
typedef struct OresRecordRegionRootHolder OresRecordRegionRootHolder;
int32_t ores_record_region_root_create(OresRecordRegionRootHolder** out);
int32_t ores_record_region_root_attach(OresRecordRegionRootHolder* holder);
int32_t ores_record_region_root_detach(OresRecordRegionRootHolder* holder);
int32_t ores_record_region_root_drop(OresRecordRegionRootHolder* holder);
int32_t ores_record_region_scratch_begin(void);
int32_t ores_record_region_scratch_end(void);
#ifdef ORESLANG_RECORD_TEST_ALLOC_FAILURE
void ores_record_test_fail_after(int64_t attempts);
void ores_record_test_exhaust_generation(void);
#endif
#ifdef __cplusplus
}
#endif
