#pragma once
#include <stdint.h>
#include <stddef.h>
#include "AttoRegionMemoryV1.h"
#ifdef __cplusplus
extern "C" {
#endif
/* The lowest stack address that compiled code may reach on the calling thread,
 * or 0 when it is not known. Compiled code asks on every entry from native code
 * and refuses a call that would go below it. The room under it is for the
 * runtime and system functions that the last call may use. */
uint64_t atto_native_stack_limit_v1(void);
/* Compiler-only scalar record storage (immutable by default, or a checked
 * writable-field mask for mutable scalar collection elements).
 * Handles carry invocation generation
 * and slot index, never an address. The synchronous root owns all records;
 * class/array views cannot outlive it. The base synchronous ABI has no
 * tracing collector, per-record free or actor transfer. Detached source
 * root storage uses the separately authenticated holder API below. */
int64_t ores_record_region_begin(void);
int64_t ores_record_region_end(void);
/* The region of a compiled main. When a record cannot be stored, the program
 * prints why and aborts, because the generated code does not look at the result. */
int64_t ores_record_region_begin_guest(void);
/* Loops free what each round made. `begin` returns a mark before the loop, and
 * `end` at the end of a round frees every record made after the mark, except
 * the `count` handles in `kept`. Those move down and get new handles. The
 * caller proves that nothing else from after the mark is used again, and that
 * no kept record holds the handle of another record from after it. Returns 1
 * if it freed or moved any, and does nothing while a record from after the mark
 * owns a resource. */
int64_t ores_record_round_begin(void);
int32_t ores_record_round_end(int64_t mark, int64_t* kept, int64_t count);
/* Frees the records of one loop round that nothing uses any more. Returns 1 if it
 * freed any. */
int64_t ores_record_region_mark(void);
int32_t ores_record_region_release(int64_t mark);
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
/* Check and read in one call: ores_record_check, or ores_record_check_shape when
 * `fields` is not negative, and then ores_record_get. `status` is 0 when `value`
 * is the field. Both parts come back in registers on the 64-bit Unix targets,
 * which generated code relies on; do not add a third one. */
typedef struct { int64_t value; int64_t status; } OresRecordField;
OresRecordField ores_record_read(int64_t handle, int64_t schema, int64_t fields, int64_t field);
/* The schema of a live record, to choose between the implementations of an
 * interface. A schema that does not match fails ores_record_check for good, so
 * that call cannot try one class after another. Returns 0 and fails the region
 * when the handle is not live. */
int64_t ores_record_schema(int64_t handle);
/* Validate exact nominal shape before inspecting a tagged sum payload. */
int64_t ores_record_check_shape(int64_t handle, int64_t schema, int64_t fields);
/* Compiler/runtime-private affine resource attachment. Only the record's
 * current owning generation may attach, borrow or retire this authority.
 * The destructor identity is part of the checked native resource type.
 * Attachment transfers the context on success; failure preserves caller
 * ownership. Retirement invokes the destructor exactly once and leaves
 * a tombstone until the generation ends, preventing reattachment.
 * A detached holder or scratch cancellation retires every live resource
 * before scrubbing record storage. Callbacks must not reenter record APIs. */
typedef void (*OresRecordResourceDrop)(void* context);
int32_t ores_record_resource_attach(int64_t handle, int64_t schema,
    void* context, OresRecordResourceDrop drop);
void* ores_record_resource_borrow(int64_t handle, int64_t schema,
    OresRecordResourceDrop drop);
int32_t ores_record_resource_drop(int64_t handle, int64_t schema,
    OresRecordResourceDrop drop);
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
/* The same, with the payload of its records in `memory`, which must outlive the
 * holder. NULL means malloc. */
int32_t ores_record_region_root_create_in(OresRecordRegionRootHolder** out, const AttoRegionMemoryV1* memory);
int32_t ores_record_region_root_attach(OresRecordRegionRootHolder* holder);
int32_t ores_record_region_root_detach(OresRecordRegionRootHolder* holder);
int32_t ores_record_region_root_drop(OresRecordRegionRootHolder* holder);
int32_t ores_record_region_scratch_begin(void);
/* A serialized CLI root alone may admit persistent scalar mutations and
 * transfer freshly owned, immutable flat records into a retained array.
 * HTTP scratch turns remain sealed. Each promoted record has a unique
 * token; retiring and reusing a physical slot never resurrects old handles.
 * Text fields use owned immutable byte spans, copied before publication;
 * field views are materialized by the compiler-private String adapter. */
int32_t ores_record_region_scratch_begin_exclusive(void);
int64_t ores_record_set_scalar(int64_t handle, int64_t schema, int64_t field, int64_t value);
typedef int (*OresRecordTextView)(int64_t handle, const char** bytes, size_t* length);
int32_t ores_record_region_retain_flat(int64_t handle, int64_t schema,
    uint64_t fields, uint64_t text_mask, OresRecordTextView view, int64_t* out);
int32_t ores_record_region_retire_flat(int64_t handle, int64_t schema);
/* 1 retained view, 2 ordinary record (out unchanged), 0 invalid. */
int32_t ores_record_region_retained_text(int64_t handle, int64_t schema,
    int64_t field, const char** bytes, size_t* length);

int32_t ores_record_region_scratch_end(void);
/* A suspended source serve lane detaches only its scratch generation. The
 * persistent root remains exclusively attachable by the next serialized lane. */
typedef struct OresDetachedRecordScratch OresDetachedRecordScratch;
int32_t ores_record_region_scratch_detach(OresDetachedRecordScratch** out);
int32_t ores_record_region_scratch_attach(OresDetachedRecordScratch** scratch);
void ores_record_region_scratch_drop(OresDetachedRecordScratch* scratch);
#ifdef ORESLANG_RECORD_TEST_ALLOC_FAILURE
void ores_record_test_fail_after(int64_t attempts);
void ores_record_test_exhaust_generation(void);
void ores_record_test_set_generation(uint64_t next);
#endif
#ifdef __cplusplus
}
#endif
