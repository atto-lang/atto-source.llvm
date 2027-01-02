#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Native actor heap experimental ABI. Actor IDs and enter tokens MUST remain
 * private to the scheduler, not exposed as forgeable guest-language values.
 * One actor turn runs at a time. Each admitted OresActorTurn is bound to its
 * physical carrier for the duration of that turn, even when the domain/epoch
 * fields of the token are known to another thread. An actor may migrate to a
 * different carrier only after leave and a fresh enter. Cross-turn loans
 * may be released without re-entering a turn, preserving async quiescence.
 * This native scalar heap does not use a tracing garbage collector; neither
 * the guest compiler nor transitive process closure is certified by that fact. */
typedef struct OresActorI64Heap OresActorI64Heap;
typedef struct { uint64_t domain, epoch; } OresActorTurn;
typedef struct { uint64_t domain, index, generation; } OresActorSlot;
typedef struct { uint64_t domain, nonce, index, generation; } OresActorLoan;
typedef struct { uint64_t domain, index, generation; } OresActorExternalLease;

/* HOST ONLY, experimental, scalar-i64 actor heap access evidence v1.
 * This records only operations through this heap ABI. It does NOT certify
 * complete Oreslang memory/synchronization coverage or race freedom.
 * Guest code must not receive this API, its output buffer, or credentials.
 */
typedef enum {
    ORES_ACTOR_HEAP_ACCESS_ALLOC = 1,
    ORES_ACTOR_HEAP_ACCESS_READ = 2,
    ORES_ACTOR_HEAP_ACCESS_WRITE = 3,
    ORES_ACTOR_HEAP_ACCESS_DROP = 4,
    ORES_ACTOR_HEAP_ACCESS_FIELD_INIT = 5,
    ORES_ACTOR_HEAP_ACCESS_FIELD_READ = 6,
    ORES_ACTOR_HEAP_ACCESS_FIELD_WRITE = 7
} OresActorHeapAccessKind;

typedef struct {
    uint64_t domain, actor_id, incarnation, turn_epoch;
    uint64_t slot_index, slot_generation;
    uint32_t kind;
} OresActorHeapAccessEvent;

typedef struct {
    uint64_t dropped;
    uint32_t stored, capacity;
    uint32_t enabled;
} OresActorHeapAccessSummary;

/* Enable before first turn; bounded 1..65536 events. Never allocates while
 * a turn executes. Returns 0 if unavailable/rejected; 1 only on admission.
 * Snapshot must be taken while no turn executes; refuses partial buffers.
 * Overflow is sticky (dropped>0); snapshots then return 0 (inconclusive)
 * while filling summary and any adequately sized diagnostic output buffer.
 * A return value of 1 confirms only buffer completeness, NOT program coverage.
 * Neither function exposes a native/guest address or recorded data value.
 */
int ores_actor_i64_heap_trace_enable(OresActorI64Heap* heap, uint32_t capacity);
int ores_actor_i64_heap_trace_snapshot(
    OresActorI64Heap* heap, OresActorHeapAccessEvent* output,
    uint32_t output_capacity, OresActorHeapAccessSummary* summary);

/* Allocated once per actor incarnation, survives any number of turns. */
OresActorI64Heap* ores_actor_i64_heap_open(uint64_t actor_id,
                                           uint64_t incarnation,
                                           uint64_t slot_capacity);
OresActorTurn ores_actor_i64_heap_enter(OresActorI64Heap* heap,
                                         uint64_t actor_id,
                                         uint64_t incarnation);
/* Nonparking admission: zero when the actor is busy, one on success.
 * No carrier is parked waiting for the heap mutex or another actor turn. */
int ores_actor_i64_heap_try_enter(OresActorI64Heap* heap,
    uint64_t actor_id, uint64_t incarnation, OresActorTurn* out);
/* Trusted DATA ingress checks both the admitted physical carrier and actor. */
int ores_actor_i64_heap_matches_turn(OresActorI64Heap* heap, OresActorTurn turn,
    uint64_t actor_id, uint64_t incarnation);
void ores_actor_i64_heap_leave(OresActorI64Heap* heap, OresActorTurn turn);
OresActorSlot ores_actor_i64_heap_new(OresActorI64Heap* heap,
                                       OresActorTurn turn, int64_t value);
/* Nonblocking host ABI for live, scheduler-owned heap pointers. Return 1
 * on success or 0 on denial or contention, leaving output and payload intact
 * on failure. The caller supplies private writable output storage. Neither
 * heap destruction races nor arbitrary native pointers are supported. */
int ores_actor_i64_heap_try_read(OresActorI64Heap* heap, OresActorTurn turn,
                                 OresActorSlot slot, int64_t* out);
int ores_actor_i64_heap_try_write(OresActorI64Heap* heap, OresActorTurn turn,
                                  OresActorSlot slot, int64_t value);
int64_t ores_actor_i64_heap_read(OresActorI64Heap* heap,
                                  OresActorTurn turn, OresActorSlot slot);
void ores_actor_i64_heap_write(OresActorI64Heap* heap,
                                 OresActorTurn turn,
                                 OresActorSlot slot, int64_t value);
void ores_actor_i64_heap_drop(OresActorI64Heap* heap,
                                OresActorTurn turn, OresActorSlot slot);
/* Compiler-owned actor-handler temporary ABI: the compiler allocates a
 * three-word token on the native stack and drops it before handler exit.
 * Tokens may not escape across await, FFI, or an actor turn boundary. */
/* On denial or exhaustion the output is unchanged. Only drop a token
 * after successful issuance. The caller owns failed-turn cleanup. */
int ores_actor_i64_heap_scoped_try_new(OresActorI64Heap* heap,
    uint64_t domain, uint64_t epoch, int64_t value, uint64_t token[3]);
void ores_actor_i64_heap_scoped_new(OresActorI64Heap* heap,
    uint64_t domain, uint64_t epoch, int64_t value, uint64_t token[3]);
void ores_actor_i64_heap_scoped_drop(OresActorI64Heap* heap,
    uint64_t domain, uint64_t epoch, uint64_t token[3]);
/* Shared read loans survive turns/await. They forbid slot writes and drops,
 * plus physical heap release, until the last loan is released. A loan cannot
 * itself dereference memory outside an admitted turn. Exclusive mutable
 * loans are deliberately NOT exposed by this experimental scalar ABI. */
OresActorLoan ores_actor_i64_heap_borrow(OresActorI64Heap* heap,
                                          OresActorTurn turn, OresActorSlot slot);
void ores_actor_i64_heap_release(OresActorI64Heap* heap, OresActorLoan loan);
/* Lifetime-only authority for an admitted continuation/FFI/I/O callback.
 * It carries no slot index or memory dereference capability. Release may run
 * on any native carrier. The scheduler owns one mutable token per callback:
 * successful/stale release consumes it by zeroing the token, so retrying that
 * same token is safe even after CONTROL has destroyed the heap. Do not clone a
 * token into independently live owners; copied stale tokens are only supported
 * for replay/ABA rejection while the heap is still alive. */
OresActorExternalLease ores_actor_i64_heap_external_acquire(
    OresActorI64Heap* heap, OresActorTurn turn);
void ores_actor_i64_heap_external_release(
    OresActorI64Heap* heap, OresActorExternalLease* lease);
/* Compiler-emitted, serial actor field ABI. Only admitted turns may access
 * fixed-layout owned fields. Field initialization is single-use. */
/* Trusted constructor ABI. writable must be 0 or 1. A denied operation
 * leaves the field unchanged and returns zero before the caller panics. */
int ores_actor_i64_heap_field_try_init(OresActorI64Heap* heap,
    uint64_t domain, uint64_t epoch, uint64_t index, int64_t initial, int writable);
void ores_actor_i64_heap_field_init(OresActorI64Heap* heap,
                                    uint64_t domain, uint64_t epoch,
                                    uint64_t index, int64_t initial);
/* For live runtime-owned heaps. Return zero on denied field access without
 * changing output, payload or access evidence. The caller must unwind the
 * failed turn. As in strict access, internal lock exhaustion is fatal. */
int ores_actor_i64_heap_field_try_read(OresActorI64Heap* heap, uint64_t domain,
    uint64_t epoch, uint64_t index, int64_t* out);
int ores_actor_i64_heap_field_try_write(OresActorI64Heap* heap, uint64_t domain,
    uint64_t epoch, uint64_t index, int64_t value);
int64_t ores_actor_i64_heap_field_read(OresActorI64Heap* heap,
                                       uint64_t domain, uint64_t epoch,
                                       uint64_t index);
/* Only compiler-declared mutable fields are writable.
 * Outstanding loans prohibit writes, including after a suspended turn. */
void ores_actor_i64_heap_field_init_mutable(OresActorI64Heap* heap,
                                            uint64_t domain, uint64_t epoch,
                                            uint64_t index, int64_t initial);
void ores_actor_i64_heap_field_write(OresActorI64Heap* heap,
                                     uint64_t domain, uint64_t epoch,
                                     uint64_t index, int64_t value);
/* Runtime-private byte field backing. A view belongs to the presently
 * admitted carrier and must be copied before field mutation/turn exit.
 * No source-visible pointer or String-region handle is stored. */
int ores_actor_heap_bytes_field_try_init(OresActorI64Heap* heap, uint64_t domain,
    uint64_t epoch, uint64_t index, const char* bytes, size_t size, int writable);
int ores_actor_heap_bytes_field_try_write(OresActorI64Heap* heap, uint64_t domain,
    uint64_t epoch, uint64_t index, const char* bytes, size_t size);
int ores_actor_heap_bytes_field_try_view(OresActorI64Heap* heap, uint64_t domain,
    uint64_t epoch, uint64_t index, const char** bytes, size_t* size);
/* Compiler-owned String fields. High-level reads copy into the current
 * invocation's String region; init and write copy into actor-owned storage. */
int ores_actor_i64_heap_string_field_try_init(OresActorI64Heap* heap, uint64_t domain,
    uint64_t epoch, uint64_t index, int64_t handle, int writable);
int ores_actor_i64_heap_string_field_try_write(OresActorI64Heap* heap, uint64_t domain,
    uint64_t epoch, uint64_t index, int64_t handle);
int ores_actor_i64_heap_string_field_try_read(OresActorI64Heap* heap, uint64_t domain,
    uint64_t epoch, uint64_t index, int64_t* out);
int ores_actor_i64_heap_is_current(OresActorI64Heap* heap, OresActorTurn turn);
int ores_actor_i64_heap_unique_id(OresActorI64Heap* heap, uint64_t domain,
    uint64_t epoch, int64_t* out);
void ores_actor_i64_heap_retire(OresActorI64Heap* heap);
/* Returns zero while a turn, read loan, or external lifetime lease is
 * outstanding; returns one and frees native memory after quiescence. Never
 * call with an invalidated heap pointer. The supervisor is responsible for
 * dropping its heap pointer after successful destroy and fencing stale users. */
int ores_actor_i64_heap_try_destroy(OresActorI64Heap* heap);

/* Hot upgrade, memory side (v1). Code-route publication, descriptors and
 * cohort control live in the deploy layer; these two calls only decide what
 * happens to the actor's owned state when its code changes.
 *
 * Both must run on the actor's own lane between turns: no turn in flight,
 * no outstanding loan, and no heap admitted on the calling carrier. Neither
 * performs I/O. Status codes are stable and shared by every backend. */
typedef enum {
    ATTO_ACTOR_HEAP_UPGRADE_OK = 0,
    ATTO_ACTOR_HEAP_UPGRADE_BUSY = 1,      /* turn, loan, or carrier admitted */
    ATTO_ACTOR_HEAP_UPGRADE_RETIRED = 2,
    ATTO_ACTOR_HEAP_UPGRADE_IDENTITY = 3,  /* actor id / incarnation mismatch */
    ATTO_ACTOR_HEAP_UPGRADE_SHAPE = 4,     /* field layout or live temporaries */
    ATTO_ACTOR_HEAP_UPGRADE_DECLINED = 5,  /* migrate function refused */
    ATTO_ACTOR_HEAP_UPGRADE_NO_MEMORY = 6
} AttoActorHeapUpgradeStatus;

/* Same state schema: the new code adopts the heap in place (zero copies).
 * field_count is the descriptor's field count; the heap must hold either no
 * initialized fields (first turn not yet run) or exactly field_count. */
int atto_actor_heap_adopt_v1(OresActorI64Heap* heap, uint64_t actor_id,
                             uint64_t incarnation, uint64_t field_count);

/* Pure, bounded state transform. Reads old_count old field values and must
 * write all new_count values. Nonzero return declines the upgrade. It runs
 * while the old heap is fenced against new turns, so it must not re-enter
 * any actor heap. */
typedef int (*AttoActorStateMigrateV1)(void* context,
                                       const int64_t* old_fields, uint64_t old_count,
                                       int64_t* new_fields, uint64_t new_count);

/* State schema change: builds a fresh heap (new domain, new_incarnation)
 * whose first new_field_count slots are initialized fields, with mutability
 * from new_field_mutable[i] != 0. On OK the old heap is destroyed (scrubbed)
 * and *out_heap receives the new one; every slot, loan and turn token minted
 * by the old heap is stale against it. On any other status nothing changed:
 * the old heap is intact and admissible, and *out_heap is NULL.
 * Fails closed with SHAPE while non-field temporaries are live, because
 * their references cannot be translated. If the old heap never ran its first
 * turn (no fields initialized), the new heap is empty and migrate_fn is not
 * called: the new code initializes its fields on its first turn. */
int atto_actor_heap_migrate_v1(OresActorI64Heap* old_heap, uint64_t actor_id,
                               uint64_t incarnation, uint64_t new_incarnation,
                               uint64_t new_slot_capacity, uint64_t new_field_count,
                               const unsigned char* new_field_mutable,
                               AttoActorStateMigrateV1 migrate_fn, void* context,
                               OresActorI64Heap** out_heap);

/* Bytes a migration would stage: the fresh heap plus its two scrubbed value
 * buffers. 0 for invalid arguments. Platform-dependent (slot layout), so
 * callers derive budgets from it rather than hard-coding sizes. */
uint64_t atto_actor_heap_migrate_staged_bytes_v1(const OresActorI64Heap* old_heap,
                                                 uint64_t new_slot_capacity,
                                                 uint64_t new_field_count);

/* atto_actor_heap_migrate_v1 with a declared staging budget (CBC05, CBC21
 * HU14). If the staged bytes exceed budget_bytes, returns NO_MEMORY before
 * allocating or touching the old heap. migrate_v1 is this with no limit. */
int atto_actor_heap_migrate_budgeted_v1(OresActorI64Heap* old_heap, uint64_t actor_id,
                               uint64_t incarnation, uint64_t new_incarnation,
                               uint64_t new_slot_capacity, uint64_t new_field_count,
                               const unsigned char* new_field_mutable,
                               AttoActorStateMigrateV1 migrate_fn, void* context,
                               uint64_t budget_bytes, OresActorI64Heap** out_heap);
#ifdef __cplusplus
}
#endif
