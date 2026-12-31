#pragma once
#include <stdint.h>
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
