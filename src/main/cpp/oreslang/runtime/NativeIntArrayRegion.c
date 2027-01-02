#include "oreslang/runtime/NativeIntArrayRegion.h"
#include "oreslang/runtime/AttoScheduleControlV1.h"
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { DEFAULT_ARRAY_SLOTS = 64, MAX_ARRAY_SLOTS = 1024, MAX_ARRAY_ELEMENTS = 65536, REGION_ELEMENT_BUDGET = 262144, CLI_MAX_ARRAY_ELEMENTS = 1048576, CLI_REGION_ELEMENT_BUDGET = 2097152, RECENT_SLOTS = 32 };

typedef struct {
    int64_t* values;
    __attribute__((aligned(8))) uint64_t capacity; // the offsets of AttoIntArrayView, on every target
    uint64_t length;
    uint64_t token;
    uint64_t parent_token; // zero for an independently owned lexical place
    uint64_t parent_index;
    uint64_t parent_ordinal; // original typed constructor leaf order
    uint64_t direct_children;
    const AttoIntArrayTextV1* text; // how to read and write an element, or NULL for the number itself
} IntArraySlot;

struct OresNativeIntArrayRegion {
    const AttoRegionMemoryV1 *memory; /* this region and its elements; NULL: malloc */
    uint64_t live_count;
    uint64_t reserved_elements;
    uint64_t slot_limit;
    uint64_t span; // high-water slot range, independent of the configured limit; slots past it are uninitialized
    uint64_t cli_profile;
    /* Monotonic storage-admission diagnostics for the region. They are not
     * guest-visible semantics and never participate in quota accounting:
     * they exist so a fixture can distinguish "empty vector, no buffer" from
     * "buffer admitted then discarded", which ordering or stdout matching
     * cannot observe. Logical handle acquisition is not an admission.
     */
    uint64_t buffer_admissions;
    uint64_t growth_events;
    uint64_t peak_reserved_elements;
    /* The complements of live_count and reserved_elements. They change together, so a
     * write to only one of a pair is found without a look at the slots. */
    uint64_t live_complement;
    uint64_t reserved_complement;
    uint64_t has_owners; /* whether an array may own another one */
    /* Every slot below it is in use, so the search for a free one starts here. */
    uint64_t first_free;
    /* Slots found last, by the low bits of their tokens. Only starting guesses: every
     * use compares the slot token, so a stale value costs a scan and never a wrong slot. */
    _Atomic uint16_t recent_slots[RECENT_SLOTS];
    IntArraySlot arrays[];
};

static _Thread_local const AttoRegionMemoryV1 *turn_memory;
void atto_int_array_region_memory(const AttoRegionMemoryV1 *memory) { turn_memory = memory; }
static _Atomic uint64_t next_array_token = 1;
/* Printed lines may still be queued for the string region's writer thread.
 * NativeStringRegion.c overrides this no-op when it is linked, so arrays do not
 * depend on the string runtime. */
void ores_string_panic_flush(void);
__attribute__((weak)) void ores_string_panic_flush(void) {}
static void fail_closed(void) { ores_string_panic_flush(); abort(); }
static uint64_t array_limit(const OresNativeIntArrayRegion* region) {
    if (!region || region->cli_profile > 1) fail_closed();
    return region->cli_profile ? CLI_MAX_ARRAY_ELEMENTS : MAX_ARRAY_ELEMENTS;
}
static uint64_t element_budget(const OresNativeIntArrayRegion* region) {
    if (!region || region->cli_profile > 1) fail_closed();
    return region->cli_profile ? CLI_REGION_ELEMENT_BUDGET : REGION_ELEMENT_BUDGET;
}


/* The status is a value-only fixed-width failure payload: no allocation,
 * no exception object, no guest pointer, and no handler reentry. A trusted
 * compiler invokes this only after it has closed/dropped its owned region.
 * The separate native error/supervisor dispatch is not available yet.
 */
void oreslang_int_array_unhandled_resource_failure(uint32_t status) {
    if (status != ORES_NATIVE_ARRAY_LIMIT &&
            status != ORES_NATIVE_ARRAY_NO_MEMORY)
        abort(); /* Invalid status is an invariant violation, not a throw. */
    abort(); /* Every unhandled ordinary resource failure is terminal. */
}


/* Test-only injector: never consume a failure on a no-op reservation.
 * Allocator failure testing must be deterministic and not need a real OOM.
 */
#ifdef ORESLANG_NATIVE_TEST_ALLOC_FAILURE
static _Atomic int64_t test_allocations_before_failure = -1;
void oreslang_int_array_test_fail_after(int64_t attempts) {
    if (attempts < -1) fail_closed();
    atomic_store_explicit(&test_allocations_before_failure, attempts, memory_order_relaxed);
}
static int test_injected_allocation_failure(void) {
    int64_t left = atomic_load_explicit(
        &test_allocations_before_failure, memory_order_relaxed);
    while (left >= 0) {
        if (left == 0) return 1;
        if (atomic_compare_exchange_weak_explicit(
                &test_allocations_before_failure, &left, left - 1,
                memory_order_relaxed, memory_order_relaxed))
            return 0;
    }
    return 0;
}
#else
static int test_injected_allocation_failure(void) { return 0; }
#endif

static uint64_t allocate_token(void) {
    uint64_t candidate = atomic_load_explicit(&next_array_token, memory_order_relaxed);
    while (candidate != 0 && candidate != UINT64_MAX) {
        if (atomic_compare_exchange_weak_explicit(
                    &next_array_token, &candidate, candidate + 1,
                    memory_order_relaxed, memory_order_relaxed))
            return candidate;
    }
    fail_closed();
    return 0;
}

#ifdef ORESLANG_NATIVE_TEST_TOKEN_EXHAUSTION
void oreslang_int_array_test_set_next_token(uint64_t value) {
    atomic_store_explicit(&next_array_token, value, memory_order_relaxed);
}
#endif

static void erase_bytes(void* data, size_t count) {
    if (!count) return;
    /* The empty asm reads the memory, so the compiler cannot drop the clear. */
    memset(data, 0, count);
    __asm__ __volatile__("" : : "r"(data) : "memory");
}

/* Only backing storage is counted: metadata wiping does not prove old
 * realloc buffers were scrubbed. This audit hook is test-only.
 */
#ifdef ORESLANG_NATIVE_TEST_ALLOC_FAILURE
static _Atomic uint64_t test_scrubbed_backing_bytes = 0;
void oreslang_int_array_test_reset_scrubbed_backing_bytes(void) {
    atomic_store_explicit(&test_scrubbed_backing_bytes, 0, memory_order_relaxed);
}
uint64_t oreslang_int_array_test_scrubbed_backing_bytes(void) {
    return atomic_load_explicit(&test_scrubbed_backing_bytes, memory_order_relaxed);
}
#endif

static void erase_backing_storage(int64_t* values, uint64_t capacity) {
    const size_t bytes = (size_t)capacity * sizeof(int64_t);
    erase_bytes(values, bytes);
#ifdef ORESLANG_NATIVE_TEST_ALLOC_FAILURE
    const volatile unsigned char* view = (const volatile unsigned char*)values;
    for (size_t i = 0; i < bytes; ++i)
        if (view[i] != 0) fail_closed();
    atomic_fetch_add_explicit(&test_scrubbed_backing_bytes, (uint64_t)bytes,
                              memory_order_relaxed);
#endif
}

/* The fast handle lookup validates its own slot; operations that change who owns
 * what additionally validate the *entire* region. Otherwise forged
 * aggregate counters can make close() free the region with live backing
 * buffers still allocated (and never zeroized), or make a new allocation
 * return a misleading ordinary quota status.
 *
 * Every create/reserve/clear/drop checks the counters against their complements in
 * constant time, and scans the slots when the region has ownership edges. Staging,
 * moving and close always scan. Element get/set never do.
 */
static const IntArraySlot* find_slot(const OresNativeIntArrayRegion* region, uint64_t token) {
    for (size_t i = 0; i < region->span; ++i)
        if (region->arrays[i].token == token) return &region->arrays[i];
    return NULL;
}

/* Validation runs at the start and end of every owned append and pop, so its
 * own cost must stay linear in the slot count. */
#ifdef ORESLANG_NATIVE_TEST_ALLOC_FAILURE
static _Atomic uint64_t test_validation_steps = 0;
uint64_t oreslang_int_array_test_take_validation_steps(void) {
    return atomic_exchange_explicit(&test_validation_steps, 0, memory_order_relaxed);
}
static void count_validation_step(void) {
    atomic_fetch_add_explicit(&test_validation_steps, 1, memory_order_relaxed);
}
#else
static void count_validation_step(void) {}
#endif

enum { OWNER_INDEX_SLOTS = 2 * MAX_ARRAY_SLOTS, NO_OWNER = MAX_ARRAY_SLOTS };
_Static_assert((OWNER_INDEX_SLOTS & (OWNER_INDEX_SLOTS - 1)) == 0,
               "owner index size must be a power of two");

static size_t mix_bucket(uint64_t a, uint64_t b, uint64_t c, size_t mask) {
    uint64_t hash = a * UINT64_C(0x9e3779b97f4a7c15);
    hash = (hash ^ (hash >> 32) ^ b) * UINT64_C(0xbf58476d1ce4e5b9);
    hash = (hash ^ (hash >> 32) ^ c) * UINT64_C(0x94d049bb133111eb);
    return (size_t)(hash ^ (hash >> 32)) & mask;
}

/* Every parent edge must name a live slot and an existing element, contain no
 * cycle, agree with the parent's child count, and give the children of one
 * element the distinct ordinals 0..n-1. Tables hold slot index + 1; at most
 * half of each table is used, so every probe finds an empty bucket. */
static void validate_owned_edges(const OresNativeIntArrayRegion* region) {
    uint16_t by_token[OWNER_INDEX_SLOTS];   /* token -> slot */
    uint16_t by_element[OWNER_INDEX_SLOTS]; /* (parent, index) -> first child */
    uint16_t by_place[OWNER_INDEX_SLOTS];   /* (parent, index, ordinal) -> child */
    uint16_t parent_of[MAX_ARRAY_SLOTS];
    uint16_t children[MAX_ARRAY_SLOTS];
    uint16_t siblings[MAX_ARRAY_SLOTS];     /* indexed by first child */
    uint16_t first_child[MAX_ARRAY_SLOTS];
    uint16_t visited[MAX_ARRAY_SLOTS];      /* 0, or 1 + the walk that saw it */
    const size_t span = (size_t)region->span;
    size_t buckets = 2;
    while (buckets < 2 * span) buckets *= 2;
    const size_t mask = buckets - 1;
    for (size_t i = 0; i < buckets; ++i)
        by_token[i] = by_element[i] = by_place[i] = 0;
    for (size_t i = 0; i < span; ++i) {
        count_validation_step();
        parent_of[i] = NO_OWNER;
        children[i] = siblings[i] = first_child[i] = visited[i] = 0;
        const uint64_t token = region->arrays[i].token;
        if (!token) continue;
        size_t at = mix_bucket(token, 0, 0, mask);
        for (; by_token[at]; at = (at + 1) & mask) {
            count_validation_step();
            if (region->arrays[by_token[at] - 1].token == token) fail_closed();
        }
        by_token[at] = (uint16_t)(i + 1);
    }
    for (size_t i = 0; i < span; ++i) {
        const IntArraySlot* slot = &region->arrays[i];
        if (!slot->parent_token) continue;
        size_t at = mix_bucket(slot->parent_token, 0, 0, mask);
        for (;; at = (at + 1) & mask) {
            count_validation_step();
            if (!by_token[at]) fail_closed(); /* no such owner */
            if (region->arrays[by_token[at] - 1].token == slot->parent_token) break;
        }
        const size_t parent = by_token[at] - 1u;
        if (slot->parent_index >= region->arrays[parent].length) fail_closed();
        parent_of[i] = (uint16_t)parent;
        ++children[parent];

        at = mix_bucket(slot->parent_token, slot->parent_index, 0, mask);
        for (; by_element[at]; at = (at + 1) & mask) {
            count_validation_step();
            const IntArraySlot* other = &region->arrays[by_element[at] - 1];
            if (other->parent_token == slot->parent_token &&
                    other->parent_index == slot->parent_index) break;
        }
        if (!by_element[at]) by_element[at] = (uint16_t)(i + 1);
        first_child[i] = (uint16_t)(by_element[at] - 1);
        ++siblings[first_child[i]];

        at = mix_bucket(slot->parent_token, slot->parent_index, slot->parent_ordinal, mask);
        for (; by_place[at]; at = (at + 1) & mask) {
            count_validation_step();
            const IntArraySlot* other = &region->arrays[by_place[at] - 1];
            if (other->parent_token == slot->parent_token &&
                    other->parent_index == slot->parent_index &&
                    other->parent_ordinal == slot->parent_ordinal) fail_closed();
        }
        by_place[at] = (uint16_t)(i + 1);
    }
    for (size_t i = 0; i < span; ++i) {
        const IntArraySlot* slot = &region->arrays[i];
        if (children[i] != slot->direct_children) fail_closed();
        if (slot->parent_token && slot->parent_ordinal >= siblings[first_child[i]])
            fail_closed();
        /* Each slot is entered once across all walks; meeting a slot of the
         * same walk again is a cycle. */
        for (size_t at = i; at != NO_OWNER; at = parent_of[at]) {
            count_validation_step();
            if (visited[at] == i + 1) fail_closed();
            if (visited[at]) break;
            visited[at] = (uint16_t)(i + 1);
        }
    }
}

static int is_empty(const IntArraySlot* slot) {
    return !slot->values && !slot->capacity && !slot->length && !slot->parent_token &&
        !slot->parent_index && !slot->parent_ordinal && !slot->direct_children;
}

/* The counters alone, in constant time. Creating, growing, clearing and dropping one
 * array happens all the time, and a region can have a thousand others. */
static void validate_region_counters(const OresNativeIntArrayRegion* region) {
    if (!region || !region->slot_limit || region->slot_limit > MAX_ARRAY_SLOTS ||
            region->span > region->slot_limit || region->live_count > region->span ||
            region->first_free > region->span ||
            region->live_complement != ~region->live_count ||
            region->reserved_complement != ~region->reserved_elements ||
            region->reserved_elements > element_budget(region)) fail_closed();
}

/* This slot is about to be empty. */
static void reopen(OresNativeIntArrayRegion* region, const IntArraySlot* slot) {
    const uint64_t at = (uint64_t)(slot - region->arrays);
    if (at < region->first_free) region->first_free = at;
}

static void count_arrays(OresNativeIntArrayRegion* region, uint64_t live, uint64_t reserved) {
    region->live_count = live;
    region->live_complement = ~live;
    region->reserved_elements = reserved;
    region->reserved_complement = ~reserved;
}

/* The counters and every slot. Gives whether an array owns another one. */
static int validate_region_accounting(const OresNativeIntArrayRegion* region) {
    validate_region_counters(region);
    uint64_t live = 0;
    uint64_t reserved = 0;
    int owned = 0;
    for (size_t i = 0; i < region->span; ++i) {
        const IntArraySlot* slot = &region->arrays[i];
        count_validation_step();
        if (slot->token == 0) {
            if (i < region->first_free) fail_closed();
            if (!is_empty(slot)) fail_closed(); /* No abandoned allocation or ownership edge. */
            continue;
        }
        if (slot->token == UINT64_MAX || slot->capacity > array_limit(region) ||
                slot->length > slot->capacity ||
                (slot->values == NULL) != (slot->capacity == 0))
            fail_closed();
        if (!slot->parent_token && (slot->parent_index || slot->parent_ordinal))
            fail_closed();
        if (slot->parent_token || slot->direct_children) owned = 1;
        ++live;
        /* capacity is at most one Mi elements, so the bounded sum cannot overflow. */
        reserved += slot->capacity;
        if (reserved > element_budget(region)) fail_closed();
    }
    if (live != region->live_count || reserved != region->reserved_elements)
        fail_closed();
    if (owned) validate_owned_edges(region);
    return owned;
}

/* Before one array changes. Ownership edges are checked with all slots; without them
 * the counters are enough, and each slot is checked when it is used. */
static void validate_change(OresNativeIntArrayRegion* region) {
    validate_region_counters(region);
    if (region->has_owners) region->has_owners = (uint64_t)validate_region_accounting(region);
}

/* Check the entire invariant before *any* use, including a no-op
 * reservation, a read and an append that would otherwise index into values.
 * This validates internal trusted metadata, not a guest-supplied pointer.
 */
static IntArraySlot* require_slot(OresNativeIntArrayRegion* region,
                                  OresNativeIntArrayHandle handle) {
    if (!region || handle == 0 || handle == UINT64_MAX) fail_closed();
    if (!region->slot_limit || region->slot_limit > MAX_ARRAY_SLOTS ||
            region->span > region->slot_limit || region->live_count == 0 || region->live_count > region->span ||
            region->reserved_elements > element_budget(region)) fail_closed();
    _Atomic uint16_t* recent = &region->recent_slots[handle % RECENT_SLOTS];
    size_t found = atomic_load_explicit(recent, memory_order_relaxed);
    if (found >= region->span || region->arrays[found].token != handle) {
        for (found = 0; found < region->span; ++found)
            if (region->arrays[found].token == handle) break;
        if (found == region->span) fail_closed();
        atomic_store_explicit(recent, (uint16_t)found, memory_order_relaxed);
    }
    IntArraySlot* slot = &region->arrays[found];
    if (slot->length > slot->capacity ||
            slot->capacity > array_limit(region) ||
            slot->capacity > region->reserved_elements ||
            (slot->values == NULL) != (slot->capacity == 0))
        fail_closed();
    return slot;
}

#ifdef ORESLANG_NATIVE_TEST_ALLOC_FAILURE
/* Test-only invalid metadata injector: the real compiler cannot reach this. */
void oreslang_int_array_test_corrupt_length(
        OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle,
        uint64_t impossible_length) {
    require_slot(region, handle)->length = impossible_length;
}

/* Test-only corruption of one ownership edge. */
void oreslang_int_array_test_corrupt_owner(
        OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle,
        OresNativeIntArrayHandle parent, uint64_t index, uint64_t ordinal,
        uint64_t direct_children) {
    IntArraySlot* slot = require_slot(region, handle);
    slot->parent_token = parent;
    slot->parent_index = index;
    slot->parent_ordinal = ordinal;
    slot->direct_children = direct_children;
}

/* Test-only corruption; never expose mutation of these private counters
 * to guest source or production builds.
 */
void oreslang_int_array_test_corrupt_region_accounting(
        OresNativeIntArrayRegion* region, uint64_t live, uint64_t reserved) {
    if (!region) fail_closed();
    region->live_count = live;
    region->reserved_elements = reserved;
}
#endif

OresNativeIntArrayStatus oreslang_int_array_try_region_open_with_limit(
        uint64_t slot_limit, OresNativeIntArrayRegion** out_region) {
    if (!out_region) fail_closed();
    if (!slot_limit || slot_limit > MAX_ARRAY_SLOTS) return ORES_NATIVE_ARRAY_LIMIT;
    if (test_injected_allocation_failure()) return ORES_NATIVE_ARRAY_NO_MEMORY;
    const size_t bytes = sizeof(OresNativeIntArrayRegion) + (size_t)slot_limit * sizeof(IntArraySlot);
    OresNativeIntArrayRegion* region = (OresNativeIntArrayRegion*)atto_region_take(turn_memory, bytes);
    if (!region) return ORES_NATIVE_ARRAY_NO_MEMORY;
    memset(region, 0, sizeof *region);
    region->memory = turn_memory;
    region->slot_limit = slot_limit;
    count_arrays(region, 0, 0);
    *out_region = region;
    return ORES_NATIVE_ARRAY_OK;
}

OresNativeIntArrayStatus oreslang_int_array_try_region_open(
        OresNativeIntArrayRegion** out_region) {
    return oreslang_int_array_try_region_open_with_limit(DEFAULT_ARRAY_SLOTS, out_region);
}

OresNativeIntArrayStatus oreslang_int_array_try_region_open_cli(
        OresNativeIntArrayRegion** out_region) {
    OresNativeIntArrayStatus status = oreslang_int_array_try_region_open(out_region);
    if (status == ORES_NATIVE_ARRAY_OK) (*out_region)->cli_profile = 1;
    return status;
}
OresNativeIntArrayStatus oreslang_int_array_try_region_open_cli_in(
        OresNativeIntArrayRegion** out_region, const AttoRegionMemoryV1* memory) {
    const AttoRegionMemoryV1* turn = turn_memory;
    turn_memory = memory;
    const OresNativeIntArrayStatus status = oreslang_int_array_try_region_open_cli(out_region);
    turn_memory = turn;
    return status;
}
OresNativeIntArrayRegion* oreslang_int_array_region_open(void) {
    OresNativeIntArrayRegion* region = NULL;
    if (oreslang_int_array_try_region_open(&region) != ORES_NATIVE_ARRAY_OK)
        fail_closed();
    return region;
}

OresNativeIntArrayStatus oreslang_int_array_try_new(
        OresNativeIntArrayRegion* region, OresNativeIntArrayHandle* out_handle) {
    if (!region || !out_handle) fail_closed();
    validate_change(region);
    if (region->live_count == region->slot_limit) return ORES_NATIVE_ARRAY_LIMIT;
    for (size_t i = region->first_free; i < region->slot_limit && i <= region->span; ++i) {
        IntArraySlot* slot = &region->arrays[i];
        if (i == region->span) memset(slot, 0, sizeof *slot); /* first use */
        if (slot->token == 0) {
            if (!is_empty(slot)) fail_closed(); /* Never reuse dirty/partially retired slots. */
            /* Logical slot acquisition counts as an allocation for the test
             * injector. On failure, metadata and out_handle stay untouched.
             */
            if (test_injected_allocation_failure()) return ORES_NATIVE_ARRAY_NO_MEMORY;
            const uint64_t token = allocate_token();
            slot->token = token;
            if (i == region->span) ++region->span;
            region->first_free = i + 1;
            count_arrays(region, region->live_count + 1, region->reserved_elements);
            *out_handle = token;
            return ORES_NATIVE_ARRAY_OK;
        }
    }
    /* Inconsistent metadata is not ordinary quota exhaustion. */
    fail_closed();
    return ORES_NATIVE_ARRAY_LIMIT;
}

OresNativeIntArrayHandle oreslang_int_array_new(OresNativeIntArrayRegion* region) {
    OresNativeIntArrayHandle handle = 0;
    if (oreslang_int_array_try_new(region, &handle) != ORES_NATIVE_ARRAY_OK)
        fail_closed();
    return handle;
}

OresNativeIntArrayStatus oreslang_int_array_try_reserve(
        OresNativeIntArrayRegion* region,
        OresNativeIntArrayHandle handle, uint64_t capacity) {
    IntArraySlot* slot = require_slot(region, handle);
    validate_change(region);
    if (capacity > array_limit(region) || capacity > SIZE_MAX / sizeof(int64_t))
        return ORES_NATIVE_ARRAY_LIMIT;
    if (capacity <= slot->capacity) return ORES_NATIVE_ARRAY_OK;
    if (region->reserved_elements > element_budget(region)) fail_closed();
    const uint64_t additional = capacity - slot->capacity;
    if (additional > element_budget(region) - region->reserved_elements)
        return ORES_NATIVE_ARRAY_LIMIT;
    if (test_injected_allocation_failure()) return ORES_NATIVE_ARRAY_NO_MEMORY;

    /* realloc() may free a relocated buffer without clearing its former
     * contents. Allocate/copy/scrub/free explicitly so growth never leaves
     * live guest data in a discarded allocator block. calloc also keeps
     * unused slots zeroed, and failure leaves the old owner untouched.
     */
    const uint64_t previous_capacity = slot->capacity;
    int64_t* grown = (int64_t*)atto_region_take_zeroed(region->memory, (size_t)capacity * sizeof(int64_t));
    if (!grown) return ORES_NATIVE_ARRAY_NO_MEMORY;
    for (uint64_t i = 0; i < slot->length; ++i)
        grown[i] = slot->values[i];
    if (slot->values) {
        if (!region->memory) erase_backing_storage(slot->values, slot->capacity);
        atto_region_give(region->memory, slot->values);
    }
    count_arrays(region, region->live_count, region->reserved_elements + additional);
    slot->capacity = capacity;
    slot->values = grown;
    ++region->buffer_admissions;
    if (previous_capacity != 0) ++region->growth_events;
    if (region->reserved_elements > region->peak_reserved_elements)
        region->peak_reserved_elements = region->reserved_elements;
    return ORES_NATIVE_ARRAY_OK;
}

void oreslang_int_array_reserve(OresNativeIntArrayRegion* region,
                               OresNativeIntArrayHandle handle, uint64_t capacity) {
    if (oreslang_int_array_try_reserve(region, handle, capacity) !=
            ORES_NATIVE_ARRAY_OK) fail_closed();
}

void atto_int_array_hold_text(OresNativeIntArrayRegion* region,
        OresNativeIntArrayHandle handle, const AttoIntArrayTextV1* text) {
    IntArraySlot* slot = require_slot(region, handle);
    if (slot->parent_token || slot->direct_children || slot->length || slot->text || !text) fail_closed();
    slot->text = text;
}
/* What a turn sees of an element. */
static int64_t shown(const IntArraySlot* slot, int64_t element) {
    return slot->text ? slot->text->show(slot->text->owner, element) : element;
}

OresNativeIntArrayStatus oreslang_int_array_try_add(
        OresNativeIntArrayRegion* region,
        OresNativeIntArrayHandle handle, int64_t value) {
    IntArraySlot* slot = require_slot(region, handle);
    if (slot->length >= array_limit(region)) return ORES_NATIVE_ARRAY_LIMIT;
    if (slot->length == slot->capacity) {
        uint64_t capacity = slot->capacity == 0 ? 4 : slot->capacity * 2;
        if (capacity > array_limit(region)) capacity = array_limit(region);
        OresNativeIntArrayStatus status =
            oreslang_int_array_try_reserve(region, handle, capacity);
        /* A geometric reservation can exceed the remaining regional quota
         * even when exactly one additional element still fits. Fall back to
         * the minimum append capacity, but only on LIMIT: NO_MEMORY remains
         * a recoverable, unchanged-state allocation failure. */
        if (status == ORES_NATIVE_ARRAY_LIMIT &&
                capacity > slot->length + 1)
            status = oreslang_int_array_try_reserve(
                region, handle, slot->length + 1);
        if (status != ORES_NATIVE_ARRAY_OK) return status;
    }
    if (slot->text && !slot->text->keep(slot->text->owner, value, &value)) return ORES_NATIVE_ARRAY_NO_MEMORY;
    slot->values[slot->length] = value;
    ++slot->length;
    ATTO_SCHEDULE_ACCESS(&slot->values[slot->length - 1], ATTO_SCHEDULE_WRITE);
    ATTO_SCHEDULE_ACCESS(&slot->length, ATTO_SCHEDULE_WRITE);
    return ORES_NATIVE_ARRAY_OK;
}

OresNativeIntArrayStatus oreslang_int_array_try_add_owned(
        OresNativeIntArrayRegion* region, OresNativeIntArrayHandle parent_handle,
        int64_t element, uint64_t child_count,
        OresNativeIntArrayHandle* const child_places[]) {
    if (!region || child_count > MAX_ARRAY_SLOTS ||
            (child_count && !child_places)) fail_closed();
    validate_region_accounting(region);
    IntArraySlot* parent = require_slot(region, parent_handle);
    IntArraySlot* children[MAX_ARRAY_SLOTS] = {0};
    for (uint64_t i = 0; i < child_count; ++i) {
        if (!child_places[i]) fail_closed();
        children[i] = require_slot(region, *child_places[i]);
        if (children[i]->parent_token) fail_closed(); /* already adopted */
        for (uint64_t j = 0; j < i; ++j)
            if (children[i] == children[j] || child_places[i] == child_places[j])
                fail_closed();
        // An owner may not adopt itself or any ancestor.
        for (const IntArraySlot* ancestor = parent; ancestor;
                ancestor = ancestor->parent_token ? find_slot(region, ancestor->parent_token) : NULL)
            if (ancestor == children[i]) fail_closed();
    }
    const uint64_t index = parent->length;
    const OresNativeIntArrayStatus status =
        oreslang_int_array_try_add(region, parent_handle, element);
    if (status != ORES_NATIVE_ARRAY_OK) return status;
    // Append succeeded; every remaining operation is allocation-free.
    for (uint64_t i = 0; i < child_count; ++i) {
        children[i]->parent_token = parent_handle;
        children[i]->parent_index = index;
        children[i]->parent_ordinal = i;
        *child_places[i] = 0;
    }
    parent->direct_children += child_count;
    if (child_count) region->has_owners = 1;
    validate_region_accounting(region);
    return ORES_NATIVE_ARRAY_OK;
}

int oreslang_int_array_try_pop_owned(OresNativeIntArrayRegion* region,
        OresNativeIntArrayHandle parent_handle, uint64_t expected_children,
        int64_t* element_out, OresNativeIntArrayHandle children_out[]) {
    if (!region || !element_out || expected_children > MAX_ARRAY_SLOTS ||
            (expected_children && !children_out)) fail_closed();
    validate_region_accounting(region);
    IntArraySlot* parent = require_slot(region, parent_handle);
    for (uint64_t i = 0; i < expected_children; ++i)
        if (children_out[i] || (void*)&children_out[i] == (void*)element_out)
            fail_closed();
    if (!parent->length) return 0;
    const uint64_t index = parent->length - 1;
    IntArraySlot* children[MAX_ARRAY_SLOTS] = {0};
    uint64_t found = 0;
    if (parent->direct_children) {
        for (size_t i = 0; i < region->span; ++i) {
            IntArraySlot* child = &region->arrays[i];
            if (child->parent_token != parent_handle || child->parent_index != index)
                continue;
            if (child->parent_ordinal >= expected_children ||
                    children[child->parent_ordinal]) fail_closed();
            children[child->parent_ordinal] = child;
            ++found;
        }
    }
    if (found != expected_children) fail_closed();
    const int64_t cell = parent->values[index];
    const int64_t element = shown(parent, cell);
    ATTO_SCHEDULE_ACCESS(&parent->values[index], 0);
    ATTO_SCHEDULE_ACCESS(&parent->values[index], ATTO_SCHEDULE_WRITE);
    ATTO_SCHEDULE_ACCESS(&parent->length, ATTO_SCHEDULE_WRITE);
    // All outputs and the exact child shape were validated before mutation.
    for (uint64_t i = 0; i < found; ++i) {
        children[i]->parent_token = 0;
        children[i]->parent_index = 0;
        children[i]->parent_ordinal = 0;
        children_out[i] = children[i]->token;
    }
    parent->direct_children -= found;
    erase_bytes(&parent->values[index], sizeof(int64_t));
    --parent->length;
    if (parent->text) parent->text->lose(parent->text->owner, cell);
    *element_out = element;
    validate_region_accounting(region);
    return 1;
}

void oreslang_int_array_add(OresNativeIntArrayRegion* region,
                           OresNativeIntArrayHandle handle, int64_t value) {
    if (oreslang_int_array_try_add(region, handle, value) !=
            ORES_NATIVE_ARRAY_OK) fail_closed();
}

uint64_t oreslang_int_array_length(OresNativeIntArrayRegion* region,
                                  OresNativeIntArrayHandle handle) {
    const IntArraySlot* slot = require_slot(region, handle);
    ATTO_SCHEDULE_ACCESS(&slot->length, 0);
    return slot->length;
}

int64_t oreslang_int_array_get(OresNativeIntArrayRegion* region,
                              OresNativeIntArrayHandle handle, uint64_t index) {
    IntArraySlot* slot = require_slot(region, handle);
    if (index >= slot->length) fail_closed();
    ATTO_SCHEDULE_ACCESS(&slot->values[index], 0);
    return shown(slot, slot->values[index]);
}

int oreslang_int_array_try_get_copy(OresNativeIntArrayRegion* region,
                                  OresNativeIntArrayHandle handle, int64_t index,
                                  int64_t* out_value) {
    /* Validate ownership *before* testing the index: even None must not be a
     * way to bypass stale, cross-region or forged authority. */
    IntArraySlot* slot = require_slot(region, handle);
    if (!out_value) fail_closed();
    if (index < 0 || (uint64_t)index >= slot->length) {
        ATTO_SCHEDULE_ACCESS(&slot->length, 0);
        return 0;
    }
    ATTO_SCHEDULE_ACCESS(&slot->values[(uint64_t)index], 0);
    *out_value = shown(slot, slot->values[(uint64_t)index]);
    return 1;
}

void oreslang_int_array_set(OresNativeIntArrayRegion* region,
                           OresNativeIntArrayHandle handle, uint64_t index,
                           int64_t value) {
    IntArraySlot* slot = require_slot(region, handle);
    if (index >= slot->length) fail_closed();
    if (slot->direct_children) {
        for (size_t i = 0; i < region->span; ++i)
            if (region->arrays[i].parent_token == handle &&
                    region->arrays[i].parent_index == index)
                fail_closed(); /* typed replacement must retire the owned element */
    }
    ATTO_SCHEDULE_ACCESS(&slot->values[index], ATTO_SCHEDULE_WRITE | ATTO_SCHEDULE_CHECKED);
    if (slot->text) {
        /* The owner remembers that there was no room, and the turn fails. */
        if (!slot->text->keep(slot->text->owner, value, &value)) return;
        slot->text->lose(slot->text->owner, slot->values[index]);
    }
    slot->values[index] = value;
}

/* Compiled code has these offsets built in. */
_Static_assert(offsetof(IntArraySlot, values) == offsetof(AttoIntArrayView, values) &&
                   offsetof(IntArraySlot, capacity) == offsetof(AttoIntArrayView, capacity) &&
                   offsetof(IntArraySlot, length) == offsetof(AttoIntArrayView, length) &&
                   offsetof(AttoIntArrayView, values) == 0 &&
                   offsetof(AttoIntArrayView, length) == 16,
               "array view layout");
const AttoIntArrayView* atto_int_array_view(OresNativeIntArrayRegion* region,
                                            OresNativeIntArrayHandle handle) {
    const IntArraySlot* slot = require_slot(region, handle);
    if (slot->direct_children) fail_closed();
    return (const AttoIntArrayView*)slot;
}

static void drop_owned_tree(OresNativeIntArrayRegion* region, IntArraySlot* slot);

static void drop_owned_children(OresNativeIntArrayRegion* region, IntArraySlot* slot) {
    if (slot->direct_children) {
        for (size_t i = 0; i < region->span; ++i) {
            IntArraySlot* child = &region->arrays[i];
            if (child->parent_token != slot->token) continue;
            drop_owned_tree(region, child);
            --slot->direct_children;
        }
        if (slot->direct_children) fail_closed();
    }
}

/* Drop every live element but keep the backing buffer. Capacity, reserved
 * element accounting and the storage-admission counters are unchanged, so a
 * resize-after-clear never admits a new buffer. This is the operation the
 * collection-storage contract requires of clear(); a clear that frees and
 * reallocates is a contract violation, not an optimization.
 */
OresNativeIntArrayStatus oreslang_int_array_try_clear(
        OresNativeIntArrayRegion* region, OresNativeIntArrayHandle handle) {
    IntArraySlot* slot = require_slot(region, handle);
    validate_change(region);
    if (slot->length == 0) return ORES_NATIVE_ARRAY_OK;
    drop_owned_children(region, slot); /* elements that own arrays release them */
    for (uint64_t i = 0; slot->text && i < slot->length; ++i)
        slot->text->lose(slot->text->owner, slot->values[i]);
    erase_backing_storage(slot->values, slot->length);
    slot->length = 0;
    return ORES_NATIVE_ARRAY_OK;
}

void oreslang_int_array_clear(OresNativeIntArrayRegion* region,
                             OresNativeIntArrayHandle handle) {
    if (oreslang_int_array_try_clear(region, handle) != ORES_NATIVE_ARRAY_OK)
        fail_closed();
}

uint64_t oreslang_int_array_capacity(OresNativeIntArrayRegion* region,
                                    OresNativeIntArrayHandle handle) {
    return require_slot(region, handle)->capacity;
}

/* Region-wide storage diagnostics. `buffer_admissions` counts successful
 * element-buffer allocations (not logical handles); `growth_events` counts
 * admissions that replaced an existing buffer. An empty vector is therefore
 * (0, 0), and clear() never moves either counter.
 */
uint64_t oreslang_int_array_buffer_admissions(OresNativeIntArrayRegion* region) {
    if (!region) fail_closed();
    return region->buffer_admissions;
}

uint64_t oreslang_int_array_growth_events(OresNativeIntArrayRegion* region) {
    if (!region) fail_closed();
    return region->growth_events;
}

uint64_t oreslang_int_array_peak_reserved_elements(OresNativeIntArrayRegion* region) {
    if (!region) fail_closed();
    return region->peak_reserved_elements;
}

static void drop_owned_tree(OresNativeIntArrayRegion* region, IntArraySlot* slot) {
    drop_owned_children(region, slot);
    if (!region->live_count || slot->capacity > region->reserved_elements)
        fail_closed();
    if (slot->values) {
        if (!region->memory) erase_backing_storage(slot->values, slot->capacity);
        atto_region_give(region->memory, slot->values);
    }
    count_arrays(region, region->live_count - 1, region->reserved_elements - slot->capacity);
    reopen(region, slot);
    erase_bytes(slot, sizeof(*slot));
}

void oreslang_int_array_drop(OresNativeIntArrayRegion* region,
                            OresNativeIntArrayHandle handle) {
    IntArraySlot* slot = require_slot(region, handle);
    validate_change(region);
    if (slot->parent_token) fail_closed(); /* only the containing owner retires it */
    drop_owned_tree(region, slot);
    validate_change(region);
}

/* A prepared array is owned by the staging scope until all n succeed.
 * Failed preparation destroys every acquired handle, in reverse order, and
 * NEVER publishes partial results or retains reserved element capacity.
 */
OresNativeIntArrayStatus oreslang_int_array_try_prepare_many(
        OresNativeIntArrayRegion* region, uint64_t n,
        OresNativeIntArrayHandle* out) {
    if (!region || (n && !out)) fail_closed();
    validate_region_accounting(region);
    if (n > region->slot_limit - region->live_count)
        return ORES_NATIVE_ARRAY_LIMIT;
    OresNativeIntArrayHandle staged[MAX_ARRAY_SLOTS] = {0};
    uint64_t initialized = 0;
    for (; initialized < n; ++initialized) {
        OresNativeIntArrayStatus status =
            oreslang_int_array_try_new(region, &staged[initialized]);
        if (status != ORES_NATIVE_ARRAY_OK) {
            while (initialized) {
                --initialized;
                oreslang_int_array_drop(region, staged[initialized]);
            }
            return status;
        }
    }
    for (uint64_t i = 0; i < n; ++i) out[i] = staged[i];
    return ORES_NATIVE_ARRAY_OK;
}

/* Fill all staged owners in isolation. This operation creates the four
 * initialized backing arrays needed by the linked queue without allowing
 * any intermediate class-field publication. Every memory/slot allocation
 * edge is fallible and every abort-free failure path rolls back all owners.
 */
OresNativeIntArrayStatus oreslang_int_array_try_prepare_filled_many(
        OresNativeIntArrayRegion* region, uint64_t n,
        const uint64_t lengths[], const int64_t values[],
        OresNativeIntArrayHandle out[]) {
    if (!region || (n && (!lengths || !values || !out))) fail_closed();
    validate_region_accounting(region);
    if (n > region->slot_limit - region->live_count)
        return ORES_NATIVE_ARRAY_LIMIT;

    /* Perform the complete input and quota validation before requesting a
     * token or a byte. This also avoids arithmetic overflow in aggregate
     * length accounting, because remaining_budget is always bounded.
     */
    uint64_t remaining_budget = element_budget(region) - region->reserved_elements;
    for (uint64_t i = 0; i < n; ++i) {
        if (lengths[i] > array_limit(region) ||
                lengths[i] > SIZE_MAX / sizeof(int64_t) ||
                lengths[i] > remaining_budget)
            return ORES_NATIVE_ARRAY_LIMIT;
        remaining_budget -= lengths[i];
    }

    OresNativeIntArrayHandle staged[MAX_ARRAY_SLOTS] = {0};
    uint64_t acquired = 0;
    OresNativeIntArrayStatus status = ORES_NATIVE_ARRAY_OK;
    for (uint64_t i = 0; i < n; ++i) {
        status = oreslang_int_array_try_new(region, &staged[i]);
        if (status != ORES_NATIVE_ARRAY_OK) goto rollback;
        ++acquired;
        if (lengths[i] == 0) continue;
        status = oreslang_int_array_try_reserve(region, staged[i], lengths[i]);
        if (status != ORES_NATIVE_ARRAY_OK) goto rollback;
        IntArraySlot* slot = require_slot(region, staged[i]);
        for (uint64_t j = 0; j < lengths[i]; ++j)
            slot->values[j] = values[i];
        slot->length = lengths[i];
    }
    for (uint64_t i = 0; i < n; ++i) out[i] = staged[i];
    return ORES_NATIVE_ARRAY_OK;

rollback:
    while (acquired != 0) {
        --acquired;
        oreslang_int_array_drop(region, staged[acquired]);
    }
    return status;
}

/* Once validation succeeds, commit makes no fallible allocation. Every
 * destination and staged source is unique, and no old destination is also a
 * staged source. Invalid handles are never treated as resource failures.
 */
void oreslang_int_array_commit_many(
        OresNativeIntArrayRegion* region, uint64_t n,
        OresNativeIntArrayHandle* const destinations[],
        OresNativeIntArrayHandle* const sources[]) {
    if (!region || n > MAX_ARRAY_SLOTS ||
            (n && (!destinations || !sources))) fail_closed();
    /* This is an ownership-publication boundary, including n == 0. Handle
     * lookups alone validate only the selected slots and cannot detect a
     * mismatched live_count/reservation for an unrelated owner. Reconcile
     * the whole bounded region before inspecting or changing any owner slot.
     */
    validate_region_accounting(region);
    OresNativeIntArrayHandle old[MAX_ARRAY_SLOTS] = {0};
    OresNativeIntArrayHandle next[MAX_ARRAY_SLOTS] = {0};
    for (uint64_t i = 0; i < n; ++i) {
        if (!destinations[i] || !sources[i] || destinations[i] == sources[i])
            fail_closed();
        old[i] = *destinations[i];
        next[i] = *sources[i];
        if (require_slot(region, next[i])->parent_token) fail_closed();
        if (old[i] && require_slot(region, old[i])->parent_token) fail_closed();
        if (next[i] == old[i]) fail_closed();
        for (uint64_t j = 0; j < i; ++j) {
            if (destinations[i] == destinations[j] ||
                    sources[i] == sources[j] ||
                    destinations[i] == sources[j] ||
                    sources[i] == destinations[j] ||
                    next[i] == next[j] ||
                    (old[i] && old[i] == old[j])) fail_closed();
        }
    }
    for (uint64_t i = 0; i < n; ++i) {
        for (uint64_t j = 0; j < n; ++j) {
            if (old[i] && old[i] == next[j]) fail_closed();
        }
    }
    for (uint64_t i = 0; i < n; ++i)
        if (old[i]) oreslang_int_array_drop(region, old[i]);
    for (uint64_t i = 0; i < n; ++i) {
        *destinations[i] = next[i];
        *sources[i] = 0;
    }
}

/* A scalar array outside any ownership forest. */
static IntArraySlot* require_scalar_slot(OresNativeIntArrayRegion* region,
                                         OresNativeIntArrayHandle handle) {
    IntArraySlot* slot = require_slot(region, handle);
    if (slot->parent_token || slot->direct_children) fail_closed();
    return slot;
}

OresNativeIntArrayStatus oreslang_int_array_try_exchange(
        OresNativeIntArrayRegion* first_region, OresNativeIntArrayHandle first,
        OresNativeIntArrayRegion* second_region, OresNativeIntArrayHandle second) {
    /* The storage changes hands, so both must give it back to one memory. */
    if (first_region == second_region || first_region->memory != second_region->memory) fail_closed();
    IntArraySlot* left = require_scalar_slot(first_region, first);
    IntArraySlot* right = require_scalar_slot(second_region, second);
    validate_region_accounting(first_region);
    validate_region_accounting(second_region);
    const uint64_t left_other = first_region->reserved_elements - left->capacity;
    const uint64_t right_other = second_region->reserved_elements - right->capacity;
    if (right->capacity > array_limit(first_region) || left->capacity > array_limit(second_region) ||
            right->capacity > element_budget(first_region) - left_other ||
            left->capacity > element_budget(second_region) - right_other)
        return ORES_NATIVE_ARRAY_LIMIT;
    const IntArraySlot kept = *left;
    left->values = right->values;
    left->capacity = right->capacity;
    left->length = right->length;
    right->values = kept.values;
    right->capacity = kept.capacity;
    right->length = kept.length;
    count_arrays(first_region, first_region->live_count, left_other + left->capacity);
    count_arrays(second_region, second_region->live_count, right_other + right->capacity);
    return ORES_NATIVE_ARRAY_OK;
}

OresNativeIntArrayStatus oreslang_int_array_try_copy_from(
        OresNativeIntArrayRegion* source_region, OresNativeIntArrayHandle source,
        OresNativeIntArrayRegion* destination_region, OresNativeIntArrayHandle destination) {
    if (source_region == destination_region) fail_closed();
    const IntArraySlot* from = require_scalar_slot(source_region, source);
    IntArraySlot* into = require_scalar_slot(destination_region, destination);
    if (from->length > into->capacity) {
        const OresNativeIntArrayStatus status = oreslang_int_array_try_reserve(
            destination_region, destination, from->length);
        if (status != ORES_NATIVE_ARRAY_OK) return status;
    }
    if (from->length) memcpy(into->values, from->values, (size_t)from->length * sizeof(int64_t));
    /* Unused storage stays zero, as after every other operation. */
    if (into->length > from->length)
        erase_bytes(into->values + from->length, (size_t)(into->length - from->length) * sizeof(int64_t));
    into->length = from->length;
    return ORES_NATIVE_ARRAY_OK;
}

OresNativeIntArrayStatus oreslang_int_array_try_transfer_many(
        OresNativeIntArrayRegion* source_region,
        OresNativeIntArrayRegion* destination_region, uint64_t n,
        OresNativeIntArrayHandle* const destinations[],
        OresNativeIntArrayHandle* const sources[]) {
    if (!source_region || !destination_region || source_region == destination_region ||
            n > MAX_ARRAY_SLOTS || (n && (!destinations || !sources))) fail_closed();
    validate_region_accounting(source_region);
    validate_region_accounting(destination_region);
    IntArraySlot* from[MAX_ARRAY_SLOTS] = {0};
    IntArraySlot* into[MAX_ARRAY_SLOTS] = {0};
    uint64_t reserved = 0;
    for (uint64_t i = 0; i < n; ++i) {
        if (!destinations[i] || !sources[i] || *destinations[i] ||
                destinations[i] == sources[i]) fail_closed();
        from[i] = require_slot(source_region, *sources[i]);
        if (from[i]->parent_token || from[i]->text) fail_closed();
        reserved += from[i]->capacity;
        for (uint64_t j = 0; j < i; ++j)
            if (from[i] == from[j] || destinations[i] == destinations[j] ||
                    sources[i] == sources[j] || destinations[i] == sources[j] ||
                    sources[i] == destinations[j]) fail_closed();
    }
    // Discover the complete ownership forest before reserving destination
    // slots. The protected parent relation guarantees each child appears once.
    uint64_t total = n;
    for (uint64_t cursor = 0; cursor < total; ++cursor) {
        if (!from[cursor]->direct_children) continue;
        for (size_t i = 0; i < source_region->span; ++i) {
            IntArraySlot* child = &source_region->arrays[i];
            if (child->parent_token != from[cursor]->token) continue;
            if (total == MAX_ARRAY_SLOTS) fail_closed();
            from[total++] = child;
            reserved += child->capacity;
        }
    }
    for (uint64_t i = 0; i < total; ++i)
        if (from[i]->capacity > array_limit(destination_region)) return ORES_NATIVE_ARRAY_LIMIT;
    if (total > destination_region->slot_limit - destination_region->live_count ||
            reserved > element_budget(destination_region) - destination_region->reserved_elements)
        return ORES_NATIVE_ARRAY_LIMIT;
    uint64_t empty = 0;
    uint64_t new_span = destination_region->span;
    for (size_t i = 0; i < destination_region->slot_limit && empty < total; ++i) {
        if (i >= destination_region->span || !destination_region->arrays[i].token) {
            into[empty++] = &destination_region->arrays[i];
            if (i >= new_span) new_span = i + 1;
        }
    }
    if (empty != total) fail_closed();
    // No fallible operation follows preparation. Backing data is never wiped
    // during transfer: only the retired metadata is cleared. Its new owner
    // remains responsible for the eventual backing scrub/drop.
    for (uint64_t i = 0; i < total; ++i) {
        *into[i] = *from[i];
        reopen(source_region, from[i]);
        erase_bytes(from[i], sizeof(*from[i]));
    }
    for (uint64_t i = 0; i < n; ++i) {
        *destinations[i] = into[i]->token;
        *sources[i] = 0;
    }
    count_arrays(source_region, source_region->live_count - total, source_region->reserved_elements - reserved);
    destination_region->span = new_span;
    if (total > n) destination_region->has_owners = 1;
    count_arrays(destination_region, destination_region->live_count + total,
                 destination_region->reserved_elements + reserved);
    validate_region_accounting(source_region);
    validate_region_accounting(destination_region);
    return ORES_NATIVE_ARRAY_OK;
}

OresNativeIntArrayStatus oreslang_int_array_try_add_owned_from_region(
        OresNativeIntArrayRegion* source_region,
        OresNativeIntArrayRegion* destination_region,
        OresNativeIntArrayHandle parent, int64_t element,
        uint64_t child_count, OresNativeIntArrayHandle* const child_places[]) {
    if (!destination_region || child_count > MAX_ARRAY_SLOTS ||
            (child_count && (!source_region || !child_places))) fail_closed();
    if (!child_count || source_region == destination_region)
        return oreslang_int_array_try_add_owned(destination_region, parent, element,
            child_count, child_places);
    (void)require_slot(destination_region, parent);
    OresNativeIntArrayHandle staged[MAX_ARRAY_SLOTS] = {0};
    OresNativeIntArrayHandle* staging[MAX_ARRAY_SLOTS];
    for (uint64_t i = 0; i < child_count; ++i) staging[i] = &staged[i];
    OresNativeIntArrayStatus status = oreslang_int_array_try_transfer_many(
        source_region, destination_region, child_count, staging, child_places);
    if (status != ORES_NATIVE_ARRAY_OK) return status;
    status = oreslang_int_array_try_add_owned(destination_region, parent, element,
        child_count, staging);
    if (status != ORES_NATIVE_ARRAY_OK) {
        // No owner or capacity changed on failed append. Restoring the
        // staging forest into its original zeroed places is allocation-free
        // and fits the exact capacity it released above.
        if (oreslang_int_array_try_transfer_many(destination_region, source_region,
                child_count, child_places, staging) != ORES_NATIVE_ARRAY_OK)
            fail_closed();
    }
    return status;
}

void oreslang_int_array_region_close(OresNativeIntArrayRegion* region) {
    validate_region_accounting(region);
    if (region->live_count || region->reserved_elements)
        fail_closed();
    const size_t bytes = sizeof(*region) + (size_t)region->span * sizeof(IntArraySlot);
    const AttoRegionMemoryV1 *memory = region->memory;
    if (!memory) erase_bytes(region, bytes);
    atto_region_give(memory, region);
}
