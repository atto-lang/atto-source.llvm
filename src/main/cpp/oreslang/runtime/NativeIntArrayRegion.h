#pragma once
#include <stdint.h>
#include "AttoRegionMemoryV1.h"
#ifdef __cplusplus
extern "C" {
#endif
/*
 * Trusted, single-owner native Array<int> storage substrate.
 *
 * This is NOT yet Oreslang source lowering, a cross-thread shared collection,
 * an unforgeable capability, or a remotely callable API. Every operation is
 * performed on one serialized owner turn. Invalid handles, bounds, quota,
 * and token exhaustion fail closed by aborting. Resource quotas return
 * statuses through checked APIs but abort via legacy entry points. The original APIs
 * also abort on resource exhaustion; checked compiler-only try_* APIs
 * instead distinguish quota and allocation failure without mutating state.
 *
 * Monotonically unique process-local handles never recycle, even when an
 * array slot or region is dropped and recreated. No raw element pointer
 * escapes this API. Region close requires prior explicit destruction.
 */
typedef struct OresNativeIntArrayRegion OresNativeIntArrayRegion;
typedef uint64_t OresNativeIntArrayHandle;
/* Compiled code opens array regions itself, so the runtime names the memory of
 * the turn that this thread is running. A region keeps the one it was opened
 * with, which must outlive it. NULL, the default, means malloc. */
void atto_int_array_region_memory(const AttoRegionMemoryV1 *memory);

/* Success=0; quota/size exhaustion and out-of-memory are recoverable.
 * Invalid, stale or cross-region handles remain fatal ownership violations.
 * On error, output arguments and existing live array data are unchanged.
 */
typedef enum {
    ORES_NATIVE_ARRAY_OK = 0,
    ORES_NATIVE_ARRAY_LIMIT = 1,
    ORES_NATIVE_ARRAY_NO_MEMORY = 2
} OresNativeIntArrayStatus;

/* First native error-handoff boundary. Called only after the compiler has
 * completed all owned-resource cleanup, or after a failed region open with
 * no published owner. Carries the exact LIMIT/NO_MEMORY tag for a future
 * guest/supervisor handler. This implementation is intentionally noreturn:
 * it never resumes into a frame whose owners have already been destroyed.
 * Other statuses are invariant failures, not catchable resource errors.
 * This ABI must remain allocation-free even on the out-of-memory path.
 */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn))
#endif
void oreslang_int_array_unhandled_resource_failure(uint32_t status);

OresNativeIntArrayStatus oreslang_int_array_try_region_open(
    OresNativeIntArrayRegion** out_region);
/* Hosted CLI text/JSON profile admits one Mi scalar elements per owner. */
OresNativeIntArrayStatus oreslang_int_array_try_region_open_cli(
    OresNativeIntArrayRegion** out_region);
/* The same in the given memory, whichever turn this thread is running. */
OresNativeIntArrayStatus oreslang_int_array_try_region_open_cli_in(
    OresNativeIntArrayRegion** out_region, const AttoRegionMemoryV1* memory);
/* Hosted typed nested-collection regions may select a checked larger slot
 * bound (1..1024). The legacy opener retains 64 slots and the same element
 * budget. Invalid/quota or allocation failure leaves out_region unchanged. */
OresNativeIntArrayStatus oreslang_int_array_try_region_open_with_limit(
    uint64_t slot_limit, OresNativeIntArrayRegion** out_region);
OresNativeIntArrayStatus oreslang_int_array_try_new(
    OresNativeIntArrayRegion* region, OresNativeIntArrayHandle* out_handle);
OresNativeIntArrayStatus oreslang_int_array_try_reserve(
    OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle, uint64_t capacity);
/* Append a typed owning element and consume its nested array owner places.
 * The compiler proves the element layout and supplies all direct owning
 * array leaves. On success the parent element holds those unique tokens;
 * dropping/transferring the parent also drops/transfers the descendants.
 * On quota/allocation failure the parent and all source places are unchanged.
 * This ABI does not mint a loan: source borrow/lifetime checking remains
 * responsible for accesses to the adopted child tokens.
 */
OresNativeIntArrayStatus oreslang_int_array_try_add_owned(
    OresNativeIntArrayRegion* region, OresNativeIntArrayHandle parent,
    int64_t element, uint64_t child_count,
    OresNativeIntArrayHandle* const child_places[]);
/* Variant used when a method builds an element's children in its local
 * region and appends into a borrowed caller-owned array. Failed append
 * restores the complete source ownership forest before returning status.
 */
OresNativeIntArrayStatus oreslang_int_array_try_add_owned_from_region(
    OresNativeIntArrayRegion* source_region,
    OresNativeIntArrayRegion* destination_region,
    OresNativeIntArrayHandle parent, int64_t element,
    uint64_t child_count, OresNativeIntArrayHandle* const child_places[]);
/* Move the last typed element out of its owner. On Some (1), all its
 * direct array children become independent owners, published in original
 * constructor-leaf order into initially zero child slots. Empty (0) leaves
 * every output unchanged. Exact child count and unique output places must
 * be proven by the compiler; mismatches are fatal, not absence.
 */
int oreslang_int_array_try_pop_owned(OresNativeIntArrayRegion* region,
    OresNativeIntArrayHandle parent, uint64_t expected_children,
    int64_t* element_out, OresNativeIntArrayHandle children_out[]);
OresNativeIntArrayStatus oreslang_int_array_try_add(
    OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle, int64_t value);

/* Prepare n independent, initially empty owned array handles. No output is
 * published until ALL preparations succeed. Partial creation is rolled back
 * in reverse order, leaving pre-existing region arrays untouched.
 * The caller supplies at least n writable handle slots.
 */
OresNativeIntArrayStatus oreslang_int_array_try_prepare_many(
    OresNativeIntArrayRegion* region, uint64_t n, OresNativeIntArrayHandle* out);

/* Transactionally prepare n fully initialized arrays, each with exactly
 * lengths[i] elements initially equal to values[i]. Arrays reserve precisely
 * their declared length (rather than repeated geometric append growth).
 * Validate the aggregate budget BEFORE allocating; if any new/reserve fails,
 * destroy all staged owners and zeroize their contents, leaving existing
 * arrays and the caller's out[] completely unchanged.
 * Caller supplies valid, nonaliased n-element lengths[], values[], out[].
 * This is a trusted compiler ABI, not a guest-callable operation.
 */
OresNativeIntArrayStatus oreslang_int_array_try_prepare_filled_many(
    OresNativeIntArrayRegion* region, uint64_t n,
    const uint64_t lengths[], const int64_t values[],
    OresNativeIntArrayHandle out[]);

/* Single-owner, allocation-free, all-or-nothing ownership transfer from n
 * distinct staged source places into n distinct destination owner places.
 * Validates every token and alias relation before mutating any place. Sources
 * are disarmed (0) after commit, old destination arrays dropped/zeroized.
 * destinations[i] and sources[i] must be writable handle-slot pointers.
 * Stale/aliased/foreign tokens or duplicate slot addresses abort.
 */
void oreslang_int_array_commit_many(OresNativeIntArrayRegion* region, uint64_t n,
    OresNativeIntArrayHandle* const destinations[],
    OresNativeIntArrayHandle* const sources[]);

/* Transfer n unique owners between distinct serialized regions without copying
 * or allocating backing storage. Destination owner places must be zero. Every
 * invariant/quota is checked before publication; LIMIT leaves both regions and
 * all owner places unchanged. Success disarms sources and preserves each token
 * in its new region; the old region rejects that token thereafter. This trusted
 * compiler ABI does not authorize concurrent access or expose raw guest pointers.
 */
OresNativeIntArrayStatus oreslang_int_array_try_transfer_many(
    OresNativeIntArrayRegion* source_region,
    OresNativeIntArrayRegion* destination_region, uint64_t n,
    OresNativeIntArrayHandle* const destinations[],
    OresNativeIntArrayHandle* const sources[]);

/* Trades the elements of two unowned scalar arrays in different regions. Both
 * handles stay valid and neither array may hold or be a child. Both regions
 * must use the same memory. LIMIT leaves both unchanged. Nothing is allocated
 * or copied. */
OresNativeIntArrayStatus oreslang_int_array_try_exchange(
    OresNativeIntArrayRegion* first_region, OresNativeIntArrayHandle first,
    OresNativeIntArrayRegion* second_region, OresNativeIntArrayHandle second);
/* Replaces the elements of an unowned scalar array with those of another one
 * in a different region, reusing its storage when that is large enough. On
 * failure the destination is unchanged. */
OresNativeIntArrayStatus oreslang_int_array_try_copy_from(
    OresNativeIntArrayRegion* source_region, OresNativeIntArrayHandle source,
    OresNativeIntArrayRegion* destination_region, OresNativeIntArrayHandle destination);

/* An array of text that outlives the turns which use it, as in the state of an
 * actor. Its elements are cells of `owner`, while a turn only knows text handles
 * of its own: reading shows a cell as a new handle, and writing keeps a copy of
 * the handle's text. `keep` returns 0 when there is no room, and `show` then
 * gives the handle 0. `lose` hears of every cell that leaves the array. Views,
 * exchange and copy_from see the cells themselves. */
typedef struct {
    void* owner;
    int (*keep)(void* owner, int64_t text, int64_t* out_cell);
    int64_t (*show)(void* owner, int64_t cell);
    void (*lose)(void* owner, int64_t cell);
} AttoIntArrayTextV1;
/* For an empty array without an owner. `text` must outlive the array. */
void atto_int_array_hold_text(OresNativeIntArrayRegion* region,
    OresNativeIntArrayHandle handle, const AttoIntArrayTextV1* text);

OresNativeIntArrayRegion* oreslang_int_array_region_open(void);
OresNativeIntArrayHandle oreslang_int_array_new(OresNativeIntArrayRegion* region);
void oreslang_int_array_reserve(OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle, uint64_t capacity);
void oreslang_int_array_add(OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle, int64_t value);
uint64_t oreslang_int_array_length(OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle);
int64_t oreslang_int_array_get(OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle, uint64_t index);
/* Safe owned scalar copy: maps to Some(value) iff the signed index is within
 * bounds; 0 maps to None. Always validates region/handle first, even on a miss.
 * Missing indices leave *out_value unchanged, including when index < 0.
 * This is a host ABI primitive, not a source-language ReadLoan/Option lowering.
 * Invalid/stale/foreign ownership or null out_value still aborts. No raw
 * element pointers escape; caller controls the lifetime of the copy.
 */
int oreslang_int_array_try_get_copy(OresNativeIntArrayRegion* region,
    OresNativeIntArrayHandle handle, int64_t index, int64_t* out_value);
void oreslang_int_array_set(OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle, uint64_t index, int64_t value);

/* Discard every live element while retaining the backing buffer. Capacity,
 * reserved-element accounting and the storage-admission counters are
 * unchanged, so a later append into the retained capacity performs no
 * allocation. Never calloc/free here: clear() is not a growth event.
 */
OresNativeIntArrayStatus oreslang_int_array_try_clear(
    OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle);
void oreslang_int_array_clear(
    OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle);

/* Capacity of one live owner. Distinct from length, and required to state
 * the clear()-retains-capacity contract executably.
 */
uint64_t oreslang_int_array_capacity(
    OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle);

/* Monotonic region storage diagnostics. `buffer_admissions` counts
 * successful element-buffer allocations (a logical handle is NOT an
 * admission); `growth_events` counts admissions replacing a live buffer.
 * Empty vector == (0, 0). These are host-visible evidence counters only:
 * guest programs may not observe them, and they never affect quota.
 */
uint64_t oreslang_int_array_buffer_admissions(OresNativeIntArrayRegion* region);
uint64_t oreslang_int_array_growth_events(OresNativeIntArrayRegion* region);
uint64_t oreslang_int_array_peak_reserved_elements(OresNativeIntArrayRegion* region);
/* Where generated code finds the elements of one array without a call for each.
 * The address holds for as long as the array does: growth, a transfer and an
 * exchange change what is stored there and never move it, so read `values` and
 * `length` again after anything that can change the array. An element address
 * is valid only for an index below the length read with it. Scalar elements
 * only: writing through a view does not retire an owned element. A dropped
 * array has the length 0. The alignment gives every target the same offsets:
 * 32-bit x86 would otherwise put `capacity` right after a 4-byte pointer. */
typedef struct {
    int64_t* values;
    __attribute__((aligned(8))) uint64_t capacity;
    uint64_t length;
} AttoIntArrayView;
const AttoIntArrayView* atto_int_array_view(OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle);
void oreslang_int_array_drop(OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle);
void oreslang_int_array_region_close(OresNativeIntArrayRegion* region);

#ifdef ORESLANG_NATIVE_TEST_TOKEN_EXHAUSTION
/* Test-only hook, intentionally absent from production builds. */
void oreslang_int_array_test_set_next_token(uint64_t token);
#endif
#ifdef ORESLANG_NATIVE_TEST_ALLOC_FAILURE
/* Test-only deterministic fault injector; -1 disables injection.
 * 0 fails the next region/new/reserve physical or logical allocation attempt,
 * 1 fails the attempt after that, and so forth; never compiled in production.
 */
void oreslang_int_array_test_fail_after(int64_t attempts);
/* Test-only audit counter for backing-buffer bytes wiped before release.
 * It excludes metadata wiping and resets without modifying owners.
 */
void oreslang_int_array_test_reset_scrubbed_backing_bytes(void);
uint64_t oreslang_int_array_test_scrubbed_backing_bytes(void);
/* Deliberately corrupt one valid live array's metadata for child-process
 * fail-closed tests. Not linked into production or exposed to Oreslang.
 */
void oreslang_int_array_test_corrupt_length(
    OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle,
    uint64_t impossible_length);
/* Test-only corruption of region aggregate counters; verifies no unsafe
 * abandonment, quota bypass or new owner publication with forged metadata.
 */
void oreslang_int_array_test_corrupt_region_accounting(
    OresNativeIntArrayRegion* region, uint64_t live, uint64_t reserved);
/* Test-only corruption of one slot's ownership edge and child count. */
void oreslang_int_array_test_corrupt_owner(
    OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle,
    OresNativeIntArrayHandle parent, uint64_t index, uint64_t ordinal,
    uint64_t direct_children);
/* Slot and table visits made by region validation since the last call. */
uint64_t oreslang_int_array_test_take_validation_steps(void);
#endif
#ifdef __cplusplus
}
#endif
