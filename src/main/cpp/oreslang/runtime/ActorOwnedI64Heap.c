#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include "oreslang/runtime/NativeActorDomainId.h"
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

/* Fixed per-actor slot and loan caps; zero guest tracing/RC.
 * This is the serial-actor native substrate. Concurrent actor messages need
 * a compiler/scheduler admission barrier before they may use this backend. */
#define MAX_SLOTS 4096u
#define MAX_LOANS 64u
#define MAX_FIELD_BYTES 65536u
#define MAX_ACTOR_BYTES 1048576u
#define MAX_EXTERNAL_LEASES 64u

typedef struct {
    int64_t value;
    uint64_t generation;
    uint32_t loans;
    unsigned char live;
    unsigned char field_mutable;
    unsigned char fixed_field;
    unsigned char byte_field;
    char* bytes;
    size_t byte_count;
} ActorSlot;

typedef struct {
    uint64_t nonce;
    uint64_t index;
    uint64_t generation;
} ActorLoanEntry;

typedef struct {
    uint64_t generation;
    unsigned char active;
} ActorExternalLeaseEntry;

struct OresActorI64Heap {
    atomic_flag mutex;
    uint64_t domain;
    uint64_t owner;
    uint64_t incarnation;
    uint64_t capacity;
    uint64_t turn_epoch;
    uint64_t next_loan_nonce;
    int turn_active;
    int retiring;
    int upgrading; /* hot-upgrade migration in progress: no new turns */
    uint32_t active_loans;
    size_t owned_field_bytes;
    uint32_t active_external_leases;
    ActorLoanEntry loan_entries[MAX_LOANS];
    ActorExternalLeaseEntry external_leases[MAX_EXTERNAL_LEASES];
    /* Optional, host-owned bounded forensic log. No hot-path allocation. */
    OresActorHeapAccessEvent* trace;
    uint32_t trace_capacity;
    uint32_t trace_count;
    uint64_t trace_dropped;
    ActorSlot slots[];
};

/* Domain IDs are 64-bit on every host. 32-bit targets must provide lock-free
 * 64-bit atomics (i686 cmpxchg8b, ARMv7 ldrexd); a libatomic lock here would
 * put a hidden mutex on actor heap admission. */
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2,
               "actor heap domains require lock-free 64-bit atomics");
static _Atomic(uint64_t) next_domain = 1;

/* CAS reservation, never fetch_add: fetch_add keeps advancing past the
 * terminal value, wraps through 0 and re-issues domain 1, so stale slots and
 * loans from the first heap would validate against a new one. */
static uint64_t reserve_domain(void) {
    return ores_native_actor_domain_reserve(&next_domain, ORES_NATIVE_DOMAIN_SCALAR);
}
/* One admitted actor heap per physical carrier, not just per logical epoch.
 * Carrier migration is permitted only after a completed leave. A stolen
 * OresActorTurn token may not authorize access on an unrelated thread. */
static _Thread_local OresActorI64Heap* carrier_heap;
static _Thread_local uint64_t carrier_epoch;

static void rejected(void) { abort(); }

/* Explicit wipe for diagnostic buffers before free. Volatile stores prevent
 * the compiler from deleting the clearing pass as a dead write. */
static void zeroize_bytes(void* memory, size_t bytes) {
    volatile unsigned char* cursor = (volatile unsigned char*)memory;
    while (bytes-- != 0) *cursor++ = 0;
}

/* Short critical sections; bounded spinning fails rather than blocking an
 * uncooperative carrier forever. Production actor scheduling must not allow
 * guest code to execute while this lock is held. */
static void lock_heap(OresActorI64Heap* heap) {
    if (!heap) rejected();
    for (unsigned i = 0; i != 1000000u; ++i) {
        if (!atomic_flag_test_and_set_explicit(&heap->mutex, memory_order_acquire)) return;
    }
    rejected();
}
static void unlock_heap(OresActorI64Heap* heap) {
    atomic_flag_clear_explicit(&heap->mutex, memory_order_release);
}

static void record_access(OresActorI64Heap* heap, OresActorTurn turn,
                          uint64_t index, uint64_t generation, uint32_t kind) {
    if (!heap->trace) return;
    if (heap->trace_count == heap->trace_capacity) {
        if (heap->trace_dropped == UINT64_MAX) rejected();
        ++heap->trace_dropped;
        return;
    }
    OresActorHeapAccessEvent* event = &heap->trace[heap->trace_count++];
    event->domain = heap->domain;
    event->actor_id = heap->owner;
    event->incarnation = heap->incarnation;
    event->turn_epoch = turn.epoch;
    event->slot_index = index;
    event->slot_generation = generation;
    event->kind = kind;
}

int ores_actor_i64_heap_trace_enable(OresActorI64Heap* heap, uint32_t capacity) {
    if (!heap || capacity == 0 || capacity > 65536u) return 0;
    lock_heap(heap);
    if (heap->trace || heap->turn_epoch != 0 || heap->turn_active || heap->retiring) {
        unlock_heap(heap);
        return 0;
    }
    OresActorHeapAccessEvent* events =
        (OresActorHeapAccessEvent*) calloc((size_t)capacity, sizeof(*events));
    if (!events) {
        unlock_heap(heap);
        return 0;
    }
    heap->trace = events;
    heap->trace_capacity = capacity;
    unlock_heap(heap);
    return 1;
}

int ores_actor_i64_heap_trace_snapshot(
    OresActorI64Heap* heap, OresActorHeapAccessEvent* output,
    uint32_t output_capacity, OresActorHeapAccessSummary* summary) {
    if (!heap || !summary) return 0;
    lock_heap(heap);
    if (!heap->trace || heap->turn_active || output_capacity < heap->trace_count
        || (heap->trace_count != 0 && !output)) {
        unlock_heap(heap);
        return 0;
    }
    /* A snapshot is all-or-nothing. Caller must independently reject
     * dropped>0; absence of overflow does not establish guest coverage. */
    if (heap->trace_count != 0)
        memcpy(output, heap->trace, (size_t)heap->trace_count * sizeof(*output));
    OresActorHeapAccessSummary result = {
        heap->trace_dropped, heap->trace_count, heap->trace_capacity, 1u
    };
    *summary = result;
    /* Lost events invalidate a complete snapshot. Keep summary.dropped
     * available for diagnostics, but never return a successful receipt. */
    const int complete = (result.dropped == 0);
    unlock_heap(heap);
    return complete;
}

static int valid_turn(OresActorI64Heap* heap, OresActorTurn turn) {
    return !heap->retiring && heap->turn_active
        && heap->domain == turn.domain && heap->turn_epoch == turn.epoch
        && carrier_heap == heap && carrier_epoch == turn.epoch;
}
int ores_actor_i64_heap_is_current(OresActorI64Heap* heap, OresActorTurn turn) {
    if (!heap || carrier_heap != heap || carrier_epoch != turn.epoch) return 0;
    lock_heap(heap);
    const int matches = valid_turn(heap, turn);
    unlock_heap(heap);
    return matches;
}
static void require_turn(OresActorI64Heap* heap, OresActorTurn turn) {
    if (!valid_turn(heap, turn)) rejected();
}
static ActorSlot* lookup_slot(OresActorI64Heap* heap, OresActorSlot slot) {
    if (slot.domain != heap->domain || slot.index >= heap->capacity) return NULL;
    ActorSlot* target = &heap->slots[slot.index];
    return target->live && target->generation == slot.generation ? target : NULL;
}

int ores_actor_i64_heap_matches_turn(OresActorI64Heap* heap, OresActorTurn turn,
        uint64_t actor_id, uint64_t incarnation) {
    if (!heap || carrier_heap != heap || carrier_epoch != turn.epoch) return 0;
    lock_heap(heap);
    const int matches = !heap->retiring && heap->turn_active &&
        heap->owner == actor_id && heap->incarnation == incarnation &&
        heap->domain == turn.domain && heap->turn_epoch == turn.epoch;
    unlock_heap(heap);
    return matches;
}
static ActorSlot* checked_slot(OresActorI64Heap* heap, OresActorSlot slot) {
    ActorSlot* target = lookup_slot(heap, slot);
    if (!target) rejected();
    return target;
}

static size_t heap_bytes(uint64_t slot_capacity) {
    return offsetof(OresActorI64Heap, slots) + (size_t) slot_capacity * sizeof(ActorSlot);
}

/* Validated arguments; NULL only when the allocation itself fails. */
static OresActorI64Heap* open_or_null(uint64_t actor_id, uint64_t incarnation,
                                      uint64_t slot_capacity) {
    if (!actor_id || !incarnation || !slot_capacity || slot_capacity > MAX_SLOTS) rejected();
    if (slot_capacity > (SIZE_MAX - offsetof(OresActorI64Heap, slots)) / sizeof(ActorSlot))
        rejected();
    OresActorI64Heap* heap = (OresActorI64Heap*) calloc(1, heap_bytes(slot_capacity));
    if (!heap) return NULL;
    atomic_flag_clear(&heap->mutex);
    const uint64_t id = reserve_domain();
    if (id == 0 || id == UINT64_MAX) rejected();
    heap->domain = id;
    heap->owner = actor_id;
    heap->incarnation = incarnation;
    heap->capacity = slot_capacity;
    heap->next_loan_nonce = 1;
    for (uint64_t i = 0; i < slot_capacity; ++i) heap->slots[i].generation = 1;
    return heap;
}

OresActorI64Heap* ores_actor_i64_heap_open(uint64_t actor_id,
                                            uint64_t incarnation,
                                            uint64_t slot_capacity) {
    OresActorI64Heap* heap = open_or_null(actor_id, incarnation, slot_capacity);
    if (!heap) rejected();
    return heap;
}

int ores_actor_i64_heap_try_enter(OresActorI64Heap* heap,
                                    uint64_t actor_id, uint64_t incarnation,
                                    OresActorTurn* out) {
    if (!heap || !out || !actor_id || !incarnation) rejected();
    if (carrier_heap != NULL) return 0;
    if (atomic_flag_test_and_set_explicit(&heap->mutex, memory_order_acquire)) return 0;
    if (actor_id != heap->owner || incarnation != heap->incarnation)
        rejected();
    if (heap->retiring || heap->upgrading || heap->turn_active) {
        unlock_heap(heap);
        return 0;
    }
    if (heap->turn_epoch == UINT64_MAX) rejected();
    ++heap->turn_epoch;
    OresActorTurn token = {heap->domain, heap->turn_epoch};
    heap->turn_active = 1;
    carrier_heap = heap;
    carrier_epoch = token.epoch;
    *out = token;
    unlock_heap(heap);
    return 1;
}

OresActorTurn ores_actor_i64_heap_enter(OresActorI64Heap* heap,
                                          uint64_t actor_id,
                                          uint64_t incarnation) {
    /* Reentrant actor turns on one native carrier are not admitted: a later
     * callback must suspend/leave the first turn before running another. */
    if (carrier_heap != NULL) rejected();
    lock_heap(heap);
    if (heap->retiring || heap->upgrading || heap->turn_active
        || actor_id != heap->owner || incarnation != heap->incarnation
        || heap->turn_epoch == UINT64_MAX) rejected();
    heap->turn_active = 1;
    ++heap->turn_epoch;
    OresActorTurn token = {heap->domain, heap->turn_epoch};
    carrier_heap = heap;
    carrier_epoch = token.epoch;
    unlock_heap(heap);
    return token;
}

void ores_actor_i64_heap_leave(OresActorI64Heap* heap, OresActorTurn turn) {
    lock_heap(heap);
    if (!heap->turn_active || turn.domain != heap->domain
            || turn.epoch != heap->turn_epoch || carrier_heap != heap
            || carrier_epoch != turn.epoch) rejected();
    heap->turn_active = 0;
    carrier_heap = NULL;
    carrier_epoch = 0;
    unlock_heap(heap);
}
static int try_new(OresActorI64Heap* heap, OresActorTurn turn,
                   int64_t value, OresActorSlot* out) {
    if (!heap || carrier_heap != heap) return 0;
    lock_heap(heap);
    if (!valid_turn(heap, turn)) {
        unlock_heap(heap);
        return 0;
    }
    for (uint64_t i = 0; i < heap->capacity; ++i) {
        ActorSlot* s = &heap->slots[i];
        if (!s->live && s->generation != UINT64_MAX) {
            s->value = value;
            s->field_mutable = 0;
            s->fixed_field = 0;
            s->live = 1;
            OresActorSlot id = {heap->domain, i, s->generation};
            record_access(heap, turn, i, s->generation, ORES_ACTOR_HEAP_ACCESS_ALLOC);
            unlock_heap(heap);
            *out = id;
            return 1;
        }
    }
    unlock_heap(heap);
    return 0;
}

OresActorSlot ores_actor_i64_heap_new(OresActorI64Heap* heap,
                                      OresActorTurn turn, int64_t value) {
    OresActorSlot slot = {0};
    if (!try_new(heap, turn, value, &slot)) rejected();
    return slot;
}
/* Caller holds the heap lock. Validate authority before looking up a slot.
 * A non-null output selects read. Denials do not record a successful access. */
static int access_locked(OresActorI64Heap* heap, OresActorTurn turn,
                         OresActorSlot slot, int64_t* out, int64_t value) {
    if (!valid_turn(heap, turn)) return 0;
    ActorSlot* target = lookup_slot(heap, slot);
    if (!target || target->byte_field) return 0;
    if (out) {
        *out = target->value;
    } else {
        /* A suspended read loan still freezes the slot across turns. */
        if (target->fixed_field || target->loans) return 0;
        target->value = value;
    }
    record_access(heap, turn, slot.index, slot.generation,
                  out ? ORES_ACTOR_HEAP_ACCESS_READ : ORES_ACTOR_HEAP_ACCESS_WRITE);
    return 1;
}

static int try_access(OresActorI64Heap* heap, OresActorTurn turn,
                      OresActorSlot slot, int64_t* out, int64_t value) {
    if (!heap || carrier_heap != heap || carrier_epoch != turn.epoch) return 0;
    if (atomic_flag_test_and_set_explicit(&heap->mutex, memory_order_acquire)) return 0;
    int ok = access_locked(heap, turn, slot, out, value);
    unlock_heap(heap);
    return ok;
}
int ores_actor_i64_heap_try_read(OresActorI64Heap* heap, OresActorTurn turn,
                                 OresActorSlot slot, int64_t* out) {
    return out && try_access(heap, turn, slot, out, 0);
}
int ores_actor_i64_heap_try_write(OresActorI64Heap* heap, OresActorTurn turn,
                                  OresActorSlot slot, int64_t value) {
    return try_access(heap, turn, slot, NULL, value);
}
int64_t ores_actor_i64_heap_read(OresActorI64Heap* heap,
                                 OresActorTurn turn, OresActorSlot slot) {
    int64_t value = 0;
    lock_heap(heap);
    if (!access_locked(heap, turn, slot, &value, 0)) rejected();
    unlock_heap(heap);
    return value;
}
void ores_actor_i64_heap_write(OresActorI64Heap* heap, OresActorTurn turn,
                                OresActorSlot slot, int64_t value) {
    lock_heap(heap);
    if (!access_locked(heap, turn, slot, NULL, value)) rejected();
    unlock_heap(heap);
}
void ores_actor_i64_heap_drop(OresActorI64Heap* heap,
                                 OresActorTurn turn, OresActorSlot slot) {
    lock_heap(heap);
    require_turn(heap, turn);
    ActorSlot* s = checked_slot(heap, slot);
    if (s->fixed_field || s->loans != 0 || s->generation == UINT64_MAX) rejected();
    s->value = 0;
    s->live = 0;
    record_access(heap, turn, slot.index, slot.generation, ORES_ACTOR_HEAP_ACCESS_DROP);
    ++s->generation;
    unlock_heap(heap);
}

int ores_actor_i64_heap_scoped_try_new(OresActorI64Heap* heap,
        uint64_t domain, uint64_t epoch, int64_t value, uint64_t token[3]) {
    OresActorTurn turn = {domain, epoch};
    OresActorSlot slot;
    if (!token || !try_new(heap, turn, value, &slot)) return 0;
    token[0] = slot.domain;
    token[1] = slot.index;
    token[2] = slot.generation;
    return 1;
}
void ores_actor_i64_heap_scoped_new(OresActorI64Heap* heap,
        uint64_t domain, uint64_t epoch, int64_t value, uint64_t token[3]) {
    if (!ores_actor_i64_heap_scoped_try_new(heap, domain, epoch, value, token))
        rejected();
}
void ores_actor_i64_heap_scoped_drop(OresActorI64Heap* heap,
        uint64_t domain, uint64_t epoch, uint64_t token[3]) {
    if (!token) rejected();
    OresActorSlot slot = {token[0], token[1], token[2]};
    OresActorTurn turn = {domain, epoch};
    ores_actor_i64_heap_drop(heap, turn, slot);
    token[0] = 0;
    token[1] = 0;
    token[2] = 0;
}

OresActorLoan ores_actor_i64_heap_borrow(OresActorI64Heap* heap,
                                           OresActorTurn turn, OresActorSlot slot) {
    lock_heap(heap);
    require_turn(heap, turn);
    ActorSlot* s = checked_slot(heap, slot);
    if (s->byte_field || s->loans == UINT32_MAX || heap->active_loans >= MAX_LOANS
        || heap->next_loan_nonce == UINT64_MAX) rejected();
    unsigned found = MAX_LOANS;
    for (unsigned i = 0; i < MAX_LOANS; ++i) {
        if (heap->loan_entries[i].nonce == 0) { found = i; break; }
    }
    if (found == MAX_LOANS) rejected();
    uint64_t nonce = heap->next_loan_nonce++;
    heap->loan_entries[found].nonce = nonce;
    heap->loan_entries[found].index = slot.index;
    heap->loan_entries[found].generation = slot.generation;
    ++heap->active_loans;
    ++s->loans;
    OresActorLoan result = {heap->domain, nonce, slot.index, slot.generation};
    unlock_heap(heap);
    return result;
}
void ores_actor_i64_heap_release(OresActorI64Heap* heap, OresActorLoan loan) {
    lock_heap(heap);
    if (loan.domain != heap->domain || loan.nonce == 0 || !heap->active_loans)
        rejected();
    for (unsigned i = 0; i < MAX_LOANS; ++i) {
        ActorLoanEntry* entry = &heap->loan_entries[i];
        if (entry->nonce != loan.nonce) continue;
        if (entry->index != loan.index || entry->generation != loan.generation
            || loan.index >= heap->capacity) rejected();
        ActorSlot* s = &heap->slots[loan.index];
        if (!s->live || s->generation != loan.generation || !s->loans)
            rejected();
        --s->loans;
        --heap->active_loans;
        memset(entry, 0, sizeof(*entry));
        unlock_heap(heap);
        return;
    }
    rejected();
}
int ores_actor_i64_heap_field_try_init(OresActorI64Heap* heap,
        uint64_t domain, uint64_t epoch, uint64_t index, int64_t initial, int writable) {
    if (!heap || carrier_heap != heap || (writable != 0 && writable != 1)) return 0;
    OresActorTurn turn = {domain, epoch};
    lock_heap(heap);
    int ok = valid_turn(heap, turn) && index < heap->capacity;
    if (ok) {
        ActorSlot* field = &heap->slots[index];
        ok = !field->live && field->generation == 1;
        if (ok) {
            field->value = initial;
            field->field_mutable = writable;
            field->fixed_field = 1;
            field->live = 1;
            record_access(heap, turn, index, field->generation, ORES_ACTOR_HEAP_ACCESS_FIELD_INIT);
        }
    }
    unlock_heap(heap);
    return ok;
}
OresActorExternalLease ores_actor_i64_heap_external_acquire(
    OresActorI64Heap* heap, OresActorTurn turn) {
    lock_heap(heap);
    require_turn(heap, turn);
    if (heap->active_external_leases >= MAX_EXTERNAL_LEASES) rejected();

    unsigned found = MAX_EXTERNAL_LEASES;
    for (unsigned i = 0; i < MAX_EXTERNAL_LEASES; ++i) {
        ActorExternalLeaseEntry* candidate = &heap->external_leases[i];
        /*
         * Generation exhaustion permanently retires only this bounded lease
         * slot. Do not recycle its authority, but also do not let one retired
         * slot deny admission while another slot remains safe to issue.
         */
        if (!candidate->active && candidate->generation != UINT64_MAX) {
            found = i;
            break;
        }
    }
    if (found == MAX_EXTERNAL_LEASES) rejected();

    ActorExternalLeaseEntry* entry = &heap->external_leases[found];
    ++entry->generation;
    entry->active = 1;
    ++heap->active_external_leases;

    OresActorExternalLease lease = {
        heap->domain, (uint64_t) found, entry->generation
    };
    unlock_heap(heap);
    return lease;
}

void ores_actor_i64_heap_external_release(
    OresActorI64Heap* heap, OresActorExternalLease* lease) {
    if (!lease) rejected();

    /* Same-token cleanup retry after successful release must not even inspect
     * heap: CONTROL may already have reclaimed it. The scheduler must serialize
     * ownership of this mutable token; copied tokens are stale-replay evidence,
     * not independent lifetime owners. */
    if (lease->domain == 0 && lease->index == 0 && lease->generation == 0) return;

    lock_heap(heap);
    if (lease->domain != heap->domain || lease->index >= MAX_EXTERNAL_LEASES
        || lease->generation == 0) {
        rejected();
    }

    ActorExternalLeaseEntry* entry = &heap->external_leases[lease->index];
    if (lease->generation > entry->generation) rejected();

    /* An older generation cannot affect a newer lease occupying this bounded
     * slot. Consume the stale token so further cleanup retries become no-ops. */
    if (lease->generation < entry->generation || !entry->active) {
        memset(lease, 0, sizeof(*lease));
        unlock_heap(heap);
        return;
    }
    if (!heap->active_external_leases) rejected();
    entry->active = 0;
    --heap->active_external_leases;
    memset(lease, 0, sizeof(*lease));
    unlock_heap(heap);
}
void ores_actor_i64_heap_field_init(OresActorI64Heap* heap,
        uint64_t domain, uint64_t epoch, uint64_t index, int64_t initial) {
    if (!ores_actor_i64_heap_field_try_init(heap, domain, epoch, index, initial, 0))
        rejected();
}

void ores_actor_i64_heap_field_init_mutable(OresActorI64Heap* heap,
        uint64_t domain, uint64_t epoch, uint64_t index, int64_t initial) {
    if (!ores_actor_i64_heap_field_try_init(heap, domain, epoch, index, initial, 1))
        rejected();
}

/* The heap pointer and output storage belong to the trusted runtime.
 * The turn, field identity and write permissions are checked under one lock.
 * Do not report a guest panic until the heap lock has been released. */
static int field_access(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch,
                        uint64_t index, int64_t* out, int64_t value) {
    if (!heap || carrier_heap != heap || carrier_epoch != epoch) return 0;
    OresActorTurn turn = {domain, epoch};
    lock_heap(heap);
    int ok = valid_turn(heap, turn) && index < heap->capacity;
    if (ok) {
        ActorSlot* field = &heap->slots[index];
        ok = field->live && field->fixed_field && !field->byte_field
            && (out || (field->field_mutable && !field->loans));
        if (ok) {
            if (out) *out = field->value;
            else field->value = value;
            record_access(heap, turn, index, field->generation,
                out ? ORES_ACTOR_HEAP_ACCESS_FIELD_READ : ORES_ACTOR_HEAP_ACCESS_FIELD_WRITE);
        }
    }
    unlock_heap(heap);
    return ok;
}

int ores_actor_i64_heap_field_try_write(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t value) {
    return field_access(heap, domain, epoch, index, NULL, value);
}

int ores_actor_i64_heap_field_try_read(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t* out) {
    return out && field_access(heap, domain, epoch, index, out, 0);
}

void ores_actor_i64_heap_field_write(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t value) {
    if (!ores_actor_i64_heap_field_try_write(heap, domain, epoch, index, value))
        rejected();
}

int64_t ores_actor_i64_heap_field_read(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, uint64_t index) {
    int64_t value = 0;
    if (!ores_actor_i64_heap_field_try_read(heap, domain, epoch, index, &value))
        rejected();
    return value;
}

/* Actor-owned immutable byte spans used only by typed UTF-8 state. The
 * provider copies before committing a replacement, and scalar field APIs
 * can never expose or overwrite the underlying storage. */
static int bytes_field_store(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch,
        uint64_t index, const char* bytes, size_t size, int init, int writable) {
    if (!heap || carrier_heap != heap || carrier_epoch != epoch || size > MAX_FIELD_BYTES
            || (size && !bytes) || (writable != 0 && writable != 1)) return 0;
    OresActorTurn turn = {domain, epoch};
    lock_heap(heap);
    int ok = valid_turn(heap, turn) && index < heap->capacity;
    if (ok) {
        ActorSlot* field = &heap->slots[index];
        ok = init ? (!field->live && field->generation == 1)
                  : (field->live && field->fixed_field && field->byte_field
                        && field->field_mutable && !field->loans);
        if (ok) {
            const size_t remaining = MAX_ACTOR_BYTES - heap->owned_field_bytes + field->byte_count;
            ok = size <= remaining;
            char* copy = ok && size ? malloc(size) : NULL;
            if (size && !copy) ok = 0;
            if (ok) {
                if (size) memcpy(copy, bytes, size);
                heap->owned_field_bytes = heap->owned_field_bytes - field->byte_count + size;
                if (field->bytes) {
                    zeroize_bytes(field->bytes, field->byte_count);
                    free(field->bytes);
                }
                field->bytes = copy;
                field->byte_count = size;
                if (init) {
                    field->live = field->fixed_field = field->byte_field = 1;
                    field->field_mutable = (unsigned char)writable;
                }
                record_access(heap, turn, index, field->generation, init
                    ? ORES_ACTOR_HEAP_ACCESS_FIELD_INIT : ORES_ACTOR_HEAP_ACCESS_FIELD_WRITE);
            }
        }
    }
    unlock_heap(heap);
    return ok;
}

int ores_actor_heap_bytes_field_try_init(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, uint64_t index, const char* bytes, size_t size, int writable) {
    return bytes_field_store(heap, domain, epoch, index, bytes, size, 1, writable);
}

int ores_actor_heap_bytes_field_try_write(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, uint64_t index, const char* bytes, size_t size) {
    return bytes_field_store(heap, domain, epoch, index, bytes, size, 0, 0);
}

int ores_actor_heap_bytes_field_try_view(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, uint64_t index, const char** bytes, size_t* size) {
    if (!heap || carrier_heap != heap || carrier_epoch != epoch || !bytes || !size) return 0;
    OresActorTurn turn = {domain, epoch};
    lock_heap(heap);
    int ok = valid_turn(heap, turn) && index < heap->capacity;
    if (ok) {
        ActorSlot* field = &heap->slots[index];
        ok = field->fixed_field && field->live && field->byte_field;
        if (ok) {
            *bytes = field->bytes ? field->bytes : "";
            *size = field->byte_count;
            record_access(heap, turn, index, field->generation, ORES_ACTOR_HEAP_ACCESS_FIELD_READ);
        }
    }
    unlock_heap(heap);
    return ok;
}

void ores_actor_i64_heap_retire(OresActorI64Heap* heap) {
    lock_heap(heap);
    heap->retiring = 1; /* no subsequent actor turn may enter */
    unlock_heap(heap);
}
int ores_actor_i64_heap_try_destroy(OresActorI64Heap* heap) {
    lock_heap(heap);
    if (!heap->retiring) rejected();
    if (heap->turn_active || heap->active_loans || heap->active_external_leases) {
        unlock_heap(heap);
        return 0;
    }
    const size_t bytes = offsetof(OresActorI64Heap, slots)
                       + (size_t) heap->capacity * sizeof(ActorSlot);
    for (uint64_t i = 0; i < heap->capacity; ++i) {
        ActorSlot* field = &heap->slots[i];
        if (field->bytes) {
            zeroize_bytes(field->bytes, field->byte_count);
            free(field->bytes);
        }
    }
    memset(heap->slots, 0, (size_t) heap->capacity * sizeof(ActorSlot));
    memset(heap->loan_entries, 0, sizeof(heap->loan_entries));
    if (heap->trace) {
        zeroize_bytes(heap->trace, (size_t)heap->trace_capacity * sizeof(*heap->trace));
        free(heap->trace);
        heap->trace = NULL;
    }
    memset(heap->external_leases, 0, sizeof(heap->external_leases));
    heap->domain = 0;
    /* Release lock before teardown; the supervisor must have fenced all
     * transport, scheduler, timer and callback handles to this heap. */
    unlock_heap(heap);
    /* Never rely on a dead memset before free: O2/LTO may remove it.
     * Preserve deterministic erasure of actor fields, loan metadata,
     * incarnation authority and the allocation header on physical release. */
    zeroize_bytes(heap, bytes);
    free(heap);
    return 1;
}

/* ---- Hot upgrade, memory side (v1) ---------------------------------- */

/* Fields occupy a prefix of the slot table (field_init writes index i).
 * Sets *fields to that prefix length and *temporaries to the number of live
 * non-field slots. Returns 0 when a field lies outside the prefix. */
static int field_layout(const OresActorI64Heap* heap, uint64_t* fields,
                        uint64_t* temporaries) {
    uint64_t k = 0, extra = 0;
    while (k < heap->capacity && heap->slots[k].live && heap->slots[k].fixed_field) {
        if (heap->slots[k].byte_field) return 0;
        ++k;
    }
    for (uint64_t i = k; i < heap->capacity; ++i) {
        if (heap->slots[i].fixed_field) return 0;
        if (heap->slots[i].live) ++extra;
    }
    *fields = k;
    *temporaries = extra;
    return 1;
}

/* Common admission for adopt/migrate. Caller holds the heap lock. */
static int upgrade_admission(const OresActorI64Heap* heap, uint64_t actor_id,
                             uint64_t incarnation) {
    if (heap->retiring) return ATTO_ACTOR_HEAP_UPGRADE_RETIRED;
    if (actor_id != heap->owner || incarnation != heap->incarnation)
        return ATTO_ACTOR_HEAP_UPGRADE_IDENTITY;
    /* An external completion still owns this heap's storage, as a loan does. */
    if (heap->turn_active || heap->upgrading || heap->active_loans
        || heap->active_external_leases)
        return ATTO_ACTOR_HEAP_UPGRADE_BUSY;
    return ATTO_ACTOR_HEAP_UPGRADE_OK;
}

int atto_actor_heap_adopt_v1(OresActorI64Heap* heap, uint64_t actor_id,
                             uint64_t incarnation, uint64_t field_count) {
    if (!heap || !actor_id || !incarnation) rejected();
    if (carrier_heap != NULL) return ATTO_ACTOR_HEAP_UPGRADE_BUSY;
    lock_heap(heap);
    int status = upgrade_admission(heap, actor_id, incarnation);
    uint64_t fields = 0, temporaries = 0;
    if (status == ATTO_ACTOR_HEAP_UPGRADE_OK
        && (field_count > heap->capacity || !field_layout(heap, &fields, &temporaries)
            || (fields != 0 && fields != field_count)))
        status = ATTO_ACTOR_HEAP_UPGRADE_SHAPE;
    unlock_heap(heap);
    return status;
}

/* Erase and free a heap that was never published to any carrier. */
static void discard_unpublished(OresActorI64Heap* heap) {
    const size_t bytes = heap_bytes(heap->capacity);
    zeroize_bytes(heap, bytes);
    free(heap);
}

static void discard_values(int64_t* values, uint64_t count) {
    if (!values) return;
    zeroize_bytes(values, (size_t) count * sizeof(int64_t));
    free(values);
}

uint64_t atto_actor_heap_migrate_staged_bytes_v1(const OresActorI64Heap* old_heap,
                                                 uint64_t new_slot_capacity,
                                                 uint64_t new_field_count) {
    if (!old_heap || !new_slot_capacity || new_slot_capacity > MAX_SLOTS
        || new_field_count > new_slot_capacity) return 0;
    /* Fresh heap plus the two scrubbed staging buffers. All terms are bounded
     * by MAX_SLOTS, so the sum cannot overflow. */
    return (uint64_t) heap_bytes(new_slot_capacity)
         + old_heap->capacity * sizeof(int64_t)
         + new_field_count * sizeof(int64_t);
}

int atto_actor_heap_migrate_v1(OresActorI64Heap* old_heap, uint64_t actor_id,
                               uint64_t incarnation, uint64_t new_incarnation,
                               uint64_t new_slot_capacity, uint64_t new_field_count,
                               const unsigned char* new_field_mutable,
                               AttoActorStateMigrateV1 migrate_fn, void* context,
                               OresActorI64Heap** out_heap) {
    return atto_actor_heap_migrate_budgeted_v1(old_heap, actor_id, incarnation,
        new_incarnation, new_slot_capacity, new_field_count, new_field_mutable,
        migrate_fn, context, UINT64_MAX, out_heap);
}

int atto_actor_heap_migrate_budgeted_v1(OresActorI64Heap* old_heap, uint64_t actor_id,
                               uint64_t incarnation, uint64_t new_incarnation,
                               uint64_t new_slot_capacity, uint64_t new_field_count,
                               const unsigned char* new_field_mutable,
                               AttoActorStateMigrateV1 migrate_fn, void* context,
                               uint64_t budget_bytes, OresActorI64Heap** out_heap) {
    if (!old_heap || !out_heap || !actor_id || !incarnation) rejected();
    *out_heap = NULL;
    if (!new_incarnation || !migrate_fn || !new_slot_capacity
        || new_slot_capacity > MAX_SLOTS || new_field_count > new_slot_capacity
        || (new_field_count != 0 && !new_field_mutable))
        return ATTO_ACTOR_HEAP_UPGRADE_SHAPE;
    if (carrier_heap != NULL) return ATTO_ACTOR_HEAP_UPGRADE_BUSY;
    /* CBC05 / HU14: refuse an over-budget staging before allocating or
     * touching the old heap. */
    if (atto_actor_heap_migrate_staged_bytes_v1(old_heap, new_slot_capacity,
                                                new_field_count) > budget_bytes)
        return ATTO_ACTOR_HEAP_UPGRADE_NO_MEMORY;

    /* Every allocation happens before the old heap is touched, so running
     * out of memory leaves it exactly as it was. capacity is immutable. */
    const uint64_t old_capacity = old_heap->capacity;
    int64_t* old_values = (int64_t*) calloc((size_t) old_capacity, sizeof(int64_t));
    int64_t* new_values = new_field_count
        ? (int64_t*) calloc((size_t) new_field_count, sizeof(int64_t)) : NULL;
    OresActorI64Heap* fresh = (old_values && (new_values || !new_field_count))
        ? open_or_null(actor_id, new_incarnation, new_slot_capacity) : NULL;
    if (!fresh) {
        discard_values(old_values, old_capacity);
        discard_values(new_values, new_field_count);
        return ATTO_ACTOR_HEAP_UPGRADE_NO_MEMORY;
    }

    lock_heap(old_heap);
    int status = upgrade_admission(old_heap, actor_id, incarnation);
    uint64_t old_fields = 0, temporaries = 0;
    if (status == ATTO_ACTOR_HEAP_UPGRADE_OK
        && (!field_layout(old_heap, &old_fields, &temporaries) || temporaries != 0))
        status = ATTO_ACTOR_HEAP_UPGRADE_SHAPE;
    if (status != ATTO_ACTOR_HEAP_UPGRADE_OK) {
        unlock_heap(old_heap);
        discard_unpublished(fresh);
        discard_values(old_values, old_capacity);
        discard_values(new_values, new_field_count);
        return status;
    }
    for (uint64_t i = 0; i < old_fields; ++i) old_values[i] = old_heap->slots[i].value;
    old_heap->upgrading = 1; /* fence: no turn may enter while we migrate */
    unlock_heap(old_heap);

    /* Fields not yet initialized: nothing to carry over. */
    const int declined = old_fields != 0
        && migrate_fn(context, old_values, old_fields, new_values, new_field_count) != 0;
    if (declined) {
        lock_heap(old_heap);
        old_heap->upgrading = 0;
        unlock_heap(old_heap);
        discard_unpublished(fresh);
        discard_values(old_values, old_capacity);
        discard_values(new_values, new_field_count);
        return ATTO_ACTOR_HEAP_UPGRADE_DECLINED;
    }
    if (old_fields != 0) {
        for (uint64_t i = 0; i < new_field_count; ++i) {
            ActorSlot* field = &fresh->slots[i];
            field->value = new_values[i];
            field->field_mutable = new_field_mutable[i] ? 1 : 0;
            field->fixed_field = 1;
            field->live = 1;
        }
    }
    discard_values(old_values, old_capacity);
    discard_values(new_values, new_field_count);

    /* Point of no return. The old heap is quiescent (no turn, loan or lease, and
     * upgrading blocked admission), so destruction cannot be refused. */
    lock_heap(old_heap);
    old_heap->upgrading = 0;
    old_heap->retiring = 1;
    unlock_heap(old_heap);
    if (!ores_actor_i64_heap_try_destroy(old_heap)) rejected();
    *out_heap = fresh;
    return ATTO_ACTOR_HEAP_UPGRADE_OK;
}
