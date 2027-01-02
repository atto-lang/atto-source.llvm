#pragma once
#include "oreslang/runtime/NativeActorScheduler.h"
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include "oreslang/runtime/NativeActorScheduler.h"
#include "oreslang/runtime/NativeLogicalTrace.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Restricted compiler-generated source-actor bootstrap: a pointer to the
 * generated constructor and fixed number of actor-owned i64 fields.
 * Returns an opaque host-owned ref; it is not a guest scalar/capability.
 * Source stop is only permitted from trusted zero-argument main.
 */
typedef void (*OresSourceActorInit)(OresActorI64Heap*, uint64_t, uint64_t);
typedef int64_t (*OresSourceActorMessage)(
    OresActorI64Heap*, uint64_t, uint64_t, int64_t);

/* Trusted host adapter for a generated scalar receive. frames belongs to
 * actor and was opened with owner=actor_slot+1 and incarnation=generation.
 * The caller owns the matching heap turn until the receive returns. Only the
 * current DATA turn may invoke the entry. Failure leaves *out unchanged. */
int oreslang_source_actor_frame_invoke_scalar(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
    OresNativeActorLogicalFramesV1* frames, OresActorI64Heap* heap,
    OresActorTurn heap_turn, OresSourceActorMessage receive,
    int64_t payload, int64_t* out);

/* String region adapter only. The handle is valid on this carrier until
 * the synchronous callback returns. A scalar entry cannot claim it. */
int oreslang_source_actor_frame_invoke_string_handle(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
    OresNativeActorLogicalFramesV1* frames, OresActorI64Heap* heap,
    OresActorTurn heap_turn, OresSourceActorMessage receive,
    int64_t region_handle, int64_t* out);
/* Resume a validated compiler segment on its retained DATA receipt and WAKE. */
int oreslang_source_actor_frame_invoke_http_resume(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
    OresNativeWakeTicket wake, OresNativeRetainedDataTicket retained,
    OresNativeActorLogicalFramesV1* frames, OresActorI64Heap* heap,
    OresActorTurn turn, OresSourceActorMessage resume, int64_t pc, int64_t* out);

/* Generated callbacks for the capture-free, actor-owned Task<int> profile.
 * A producer reports checked arithmetic failure with 0 and no result. */
typedef int (*OresSourceActorTaskBody)(int64_t* result);
typedef int64_t (*OresSourceActorTaskResume)(int64_t result);
enum {
    ORES_SOURCE_ACTOR_TASK_SLEEP = 1,
    ORES_SOURCE_ACTOR_TASK_COOPERATE = 2,
    ORES_SOURCE_ACTOR_TASK_MAX_STEPS = 32
};
typedef struct {
    uint64_t kind;
    uint64_t delay_ns;
} OresSourceActorTaskStep;
typedef int64_t (*OresSourceActorContinuation)(void* actor);
typedef uint64_t OresSourceActorId;
typedef int64_t (*OresSourceActorIdContinuation)(OresSourceActorId actor);

enum {
    ORES_SOURCE_ACTOR_STARTUP_PENDING = 0,
    ORES_SOURCE_ACTOR_STARTUP_INITIALIZING = 1,
    ORES_SOURCE_ACTOR_STARTUP_READY = 2,
    ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY = 3
};

/* Read-only host lifecycle observation. TERMINATED_BEFORE_READY corresponds
 * to a failed get_ready observer while get_done still completes normally. */
int oreslang_source_actor_ready_status(void* actor);

/* Runtime-only observation. A synchronous DATA callback settles on return.
 * A suspended receiver settles on WAKE or a panicking TASK; STOP instead abandons its
 * retained receipt after physical frame cleanup. Failed turns count as
 * processed but never as successful results.
 */
#define ORES_SOURCE_ACTOR_FAILURE_FRAME UINT64_C(0xA7700001)
#define ORES_SOURCE_ACTOR_FAILURE_TASK UINT64_C(0xA7700002)
/* A checked guest failure, such as integer overflow, in a receiver, initializer, task body or resume function. Constructor failure consumes no DATA receipt. */
#define ORES_SOURCE_ACTOR_FAILURE_PANIC UINT64_C(0xA7700003)
typedef struct {
    uint64_t processed_callbacks;
    uint64_t successful_messages;
    uint64_t failed_messages;
    uint64_t failure_code;
    int64_t last_success_result;
    int stop_requested;
} OresSourceActorMessageReceipt;

/* Caller must keep the opaque SourceActor ref alive through this call.
 * These are trusted runtime diagnostics, not a guest-writable capability.
 */
int oreslang_source_actor_message_receipt(
    void* actor, OresSourceActorMessageReceipt* out);
int oreslang_source_actor_message_receipt_id(
    OresSourceActorId actor, OresSourceActorMessageReceipt* out);

/* Non-aborting status variant for trusted lowering/tests. A successful send
 * admits work, but does not guarantee processing before a competing STOP. */
int oreslang_source_actor_try_send(void* actor, int64_t payload);


#ifdef ORESLANG_SOURCE_ACTOR_TESTING
/* Deterministic startup-race proof hooks. They pause only the reserved
 * initialization CONTROL callback before it decides whether construction may
 * begin; they are not linked into ordinary source programs. */
void oreslang_source_actor_test_hold_initialization(int hold);
int oreslang_source_actor_test_initialization_entered(void);
void oreslang_source_actor_test_hold_readiness_publication(int hold);
int oreslang_source_actor_test_readiness_publication_entered(void);
/* Atomic count of priority supervisor terminal notices processed on the
 * root actor CONTROL lane; useful for exact once-delivery test receipts. */
uint64_t oreslang_source_actor_test_terminal_notices(void);
uint64_t oreslang_source_actor_test_panic_notices(void);
uint64_t oreslang_source_actor_test_stopped_notices(void);
uint64_t oreslang_source_actor_test_last_panic_code(void);
/* Deny logical frame admission for the exact actor's next DATA turn. */
int oreslang_source_actor_test_fail_frame_admission(OresSourceActorId actor);
uint64_t oreslang_source_actor_test_timer_arms(OresSourceActorId actor);
#endif

void* oreslang_source_actor_spawn(OresSourceActorInit initializer,
                                  OresSourceActorMessage on_message,
                                  uint64_t fields);

/*
 * Checked source actor identity v1: the nonzero uint64 is an opaque
 * compiler-owned actor-incarnation ID, never an address cast to an integer.
 * IDs are process-monotonic and never reused, including across group reopen
 * and scheduler slot/allocation address reuse. Exhaustion fails closed before
 * wrapping. This is a trusted compiler/native ABI, NOT a cryptographic bearer
 * capability or an FFI/untrusted actor interface.
 *
 * All checked operations resolve ID -> live SourceActor under group.mutex.
 * Checked Future continuation callbacks MUST use
 * OresSourceActorIdContinuation directly: never cast a void* callback to an
 * integer-ID callback. The legacy pointer functions remain compatibility-only
 * and are not protected from allocation-address ABA.
 */
OresSourceActorId oreslang_source_actor_spawn_id(
    OresSourceActorInit initializer,
    OresSourceActorMessage on_message,
    uint64_t fields);
/*
 * Atto hot code route v1: same-incarnation handler replacement.
 *
 * Trusted host / deployment-controller ABI only; never a guest capability.
 * The actor keeps its ID, mailbox, supervisor link and actor-owned heap; only
 * the compiled DATA receiver changes. Publication records a PENDING route; the
 * actor adopts it at the start of its next DATA turn, on its own lane, so:
 *   - a turn never mixes images, and mail admitted before publication is
 *     handled by whichever image is current when its turn starts;
 *   - the previous image's lease is released by the actor only after it has
 *     left that image (or at physical finalization).
 * The caller must already have verified that the new receiver was compiled
 * for the same actor state schema and DATA protocol (see AttoActorDeployV1.h);
 * this layer re-checks only the heap field count.
 *
 * Generations are per incarnation, start at 1, never wrap or repeat. A route
 * published but not yet adopted may be superseded by a newer publication; the
 * superseded lease is released (outside group.mutex).
 */
typedef struct AttoActorCodeLeaseV1 {
    /* Nonblocking, must not call back into the actor runtime. Invoked exactly
     * once per lease handed to a successful publication. */
    void (*release)(struct AttoActorCodeLeaseV1* self);
} AttoActorCodeLeaseV1;

enum {
    ATTO_ACTOR_CODE_OK = 0,
    ATTO_ACTOR_CODE_BAD_ACTOR = 1,     /* unknown, stale or stopping incarnation */
    ATTO_ACTOR_CODE_STALE_GENERATION = 2,
    ATTO_ACTOR_CODE_UNSUPPORTED = 3,   /* e.g. suspending Task<int> receiver profile */
    ATTO_ACTOR_CODE_SHAPE_MISMATCH = 4,
    ATTO_ACTOR_CODE_EXHAUSTED = 5,
    ATTO_ACTOR_CODE_MIGRATION_PENDING = 6, /* an unadopted schema migration is pending */
    ATTO_ACTOR_CODE_MIGRATION_FAILED = 7   /* the last migration failed; settle it first */
};

/* Non-null lease objects are exclusive one-shot transfers and must not be
 * shared among routes or actors. Same-actor aliases are refused.
 * On ATTO_ACTOR_CODE_OK, one reference of `lease` (may be NULL for a
 * statically linked image) transfers to the actor and *out_generation is the
 * new published generation (== expected_generation + 1). On any other result
 * the caller still owns `lease`. */
int atto_source_actor_publish_code_v1(
    OresSourceActorId actor, OresSourceActorMessage on_message, uint64_t fields,
    AttoActorCodeLeaseV1* lease, uint64_t expected_generation,
    uint64_t* out_generation);
/* Schema-changing route: like publish_code_v1, but on adoption the actor's
 * heap is migrated with atto_actor_heap_migrate_v1 (same incarnation) into
 * new_slots slots whose first new_fields are fields with the given
 * mutability; `migrate(context, old, n_old, new, n_new)` maps the values.
 * old_slots must equal the latest published layout. `migrate`, `context`
 * and `new_field_mutable` must stay valid while `lease` is held. If the
 * migration fails at adoption, the old heap and route stay live, the lease
 * is released, and atto_source_actor_route_failure_v1 reports the heap
 * status (ATTO_ACTOR_HEAP_UPGRADE_*). */
int atto_source_actor_publish_migration_v1(
    OresSourceActorId actor, OresSourceActorMessage on_message,
    uint64_t old_slots, uint64_t new_slots, uint64_t new_fields,
    const unsigned char* new_field_mutable,
    AttoActorStateMigrateV1 migrate, void* context,
    AttoActorCodeLeaseV1* lease, uint64_t expected_generation,
    uint64_t* out_generation);
/* Budgeted variant (#662 s3 "reserve ... migration, heap"; atto-cbc21 HU14):
 * adoption calls atto_actor_heap_migrate_budgeted_v1 with budget_bytes
 * (UINT64_MAX = unlimited); over budget fails with
 * ATTO_ACTOR_HEAP_UPGRADE_NO_MEMORY before any allocation or old-heap access.
 * old_fields (> 0) is the current field count: the old heap is read on the
 * actor lane before the migration call, so migration evidence exists even
 * when the migrator never runs. publish_migration_v1 = this with
 * old_fields 0 and an unlimited budget. */
int atto_source_actor_publish_migration_budgeted_v1(
    OresSourceActorId actor, OresSourceActorMessage on_message,
    uint64_t old_slots, uint64_t old_fields, uint64_t new_slots, uint64_t new_fields,
    const unsigned char* new_field_mutable,
    AttoActorStateMigrateV1 migrate, void* context, uint64_t budget_bytes,
    AttoActorCodeLeaseV1* lease, uint64_t expected_generation,
    uint64_t* out_generation);
/* Bytes a migration of this actor's current heap into the given layout
 * would stage (atto_actor_heap_migrate_staged_bytes_v1); 0 if unknown. */
uint64_t atto_source_actor_migration_staged_bytes_v1(
    OresSourceActorId actor, uint64_t new_slots, uint64_t new_fields);
/* Turns run by the image the actor currently executes. A turn the previous
 * image finished after a newer route was published is never included. */
typedef struct AttoActorCodeEvidenceV1 {
    uint64_t published, adopted;   /* generations */
    uint64_t succeeded, failed;    /* turns since `adopted` was adopted */
    int route_failure;             /* as atto_source_actor_route_failure_v1 */
    int stopped;                   /* crashed, stopping or being joined */
} AttoActorCodeEvidenceV1;
/* Returns 1, or 0 for an unknown/stale (already joined) ID. */
int atto_source_actor_code_evidence_v1(OresSourceActorId actor, AttoActorCodeEvidenceV1* out);
/* 0 = last migrating adoption succeeded (or none), >0 = heap status of the
 * failed one, -1 = unknown/stale ID. */
int atto_source_actor_route_failure_v1(OresSourceActorId actor);
/* After a failed migration the actor still runs the code and state it had
 * before, but publishers may already count on the new layout, and slot counts
 * alone cannot tell the two apart (a renamed field keeps the count). Every
 * publication is refused with MIGRATION_FAILED until the publisher calls this
 * to confirm that it knows the old schema is live. Returns 1 if there was
 * such a failure, which admits one publication; otherwise 0. */
int atto_source_actor_settle_failed_migration_v1(OresSourceActorId actor);
/* Old-heap field values around the last migrating adoption that reached the
 * migrator: `before` = the values the migrator was given; `after` = the old
 * heap re-read after a refusal (valid only then). Returns 1 if recorded and
 * capacity suffices. Evidence for atto-cbc21 HU07/HU14 old-heap digests. */
int atto_source_actor_migration_evidence_v1(
    OresSourceActorId actor, int64_t* before, int64_t* after,
    uint64_t capacity, uint64_t* out_count, int* out_after_valid);

/* spawn_id variant whose incarnation holds `lease` (may be NULL) on the image
 * that provides `initializer`/`on_message` from birth, so a dynamically
 * loaded image cannot be retired while this incarnation can still run it.
 * The lease is released at the first code adoption or at finalization. */
OresSourceActorId atto_source_actor_spawn_leased_v1(
    OresSourceActorInit initializer, OresSourceActorMessage on_message,
    uint64_t fields, AttoActorCodeLeaseV1* lease);
/* Experimental trusted host-only same-profile Task<int> route. All callback
 * pointers and the immutable plan must belong to the supplied pinned image
 * (NULL lease is allowed only for resident code). Caller verifies schema and
 * protocol identity; the runtime checks field count and plan shape. The
 * actor owns an adopted route lease from DATA admission through retained DATA
 * settlement/STOP. A pending replacement is adopted only at the next DATA
 * boundary, never by a TASK or WAKE callback. No state migration, task cohort
 * admission, parallel DATA turns or compiler deployment descriptor is implied.
 * Non-null leases must be distinct one-shot objects, not shared among actors.
 * On successful publish ownership transfers; on failure caller retains it.
 * Spawn follows the existing fail-stop checked actor admission contract. */
typedef struct {
    OresSourceActorTaskBody body;
    OresSourceActorTaskResume resume;
    const OresSourceActorTaskStep* steps;
    uint64_t step_count;
} AttoActorTaskRouteV1;
OresSourceActorId atto_source_actor_spawn_task_leased_v1(
    OresSourceActorInit initializer, uint64_t fields,
    AttoActorTaskRouteV1 route, AttoActorCodeLeaseV1* lease);
int atto_source_actor_publish_task_code_v1(
    OresSourceActorId actor, uint64_t fields, AttoActorTaskRouteV1 route,
    AttoActorCodeLeaseV1* lease, uint64_t expected_generation,
    uint64_t* out_generation);
/* published: latest published generation; adopted: generation the actor's
 * turns currently run. Returns 1, or 0 for an unknown/stale ID. */
int atto_source_actor_code_generation_v1(
    OresSourceActorId actor, uint64_t* published, uint64_t* adopted);

OresSourceActorId oreslang_source_actor_spawn_task_id(
    OresSourceActorInit initializer,
    OresSourceActorTaskBody body, OresSourceActorTaskResume resume,
    uint64_t fields);
/* Compiler-owned immutable plan lives with the code image. */
OresSourceActorId oreslang_source_actor_spawn_planned_task_id(
    OresSourceActorInit initializer, OresSourceActorTaskBody body,
    OresSourceActorTaskResume resume, uint64_t fields,
    const OresSourceActorTaskStep* steps, uint64_t step_count);
/* Trusted hosted actor profile. The host grants an exclusive read loan to a
 * connected stream socket through physical join. It retains descriptor
 * ownership. Each DATA turn awaits one byte or its relative deadline, then
 * passes the byte (0..255), timeout (-1), or EOF (-2) to the compiled resume
 * entry. Invalid descriptors and unavailable pollers reject with ID 0. */
OresSourceActorId oreslang_source_actor_spawn_host_read_id(
    OresSourceActorInit initializer, OresSourceActorTaskResume resume,
    uint64_t fields, int fd, uint64_t timeout_ns);
int oreslang_source_actor_ready_status_id(OresSourceActorId actor);
/* Trusted outer host only; returns READY, TERMINATED_BEFORE_READY, or -1
 * for invalid/stale ID, actor carrier, join-claimed, or observer limit.
 * Never use as a guest Future or asynchronous actor operation. */
int oreslang_source_actor_wait_ready_blocking_id(OresSourceActorId actor);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
unsigned oreslang_source_actor_test_blocking_ready_waiters(OresSourceActorId actor);
int oreslang_source_actor_test_join_claimed(OresSourceActorId actor);
uint64_t oreslang_source_actor_test_io_arms(OresSourceActorId actor);
#endif
/* Single admission attempt. A missing or retired ID with no live binding
 * returns INVALID_REF. For a live receiver the scheduler decides under its
 * lock, including TERMINATED after STOP and UNHEALTHY during a panic fence.
 * ACCEPTED is zero and promises admission only, never handler completion. */
OresNativeSendStatus oreslang_source_actor_send_status_id(
    OresSourceActorId identity, int64_t payload);
/* Trusted host ABI for compiler-emitted transition-only actors.
 * Admission copies the caller's frame and reserves space for its receipt. */
enum { ORES_SOURCE_PROTOCOL_RECEIPT_SIZE = 34 };
OresSourceActorId oreslang_source_actor_spawn_protocol_id(
    const uint8_t* plan, uint64_t length);
uint64_t oreslang_source_actor_encode_protocol_data(const uint8_t* digest,
    uint64_t tag, const int64_t* fields, uint64_t count, uint8_t* out, uint64_t capacity);
int oreslang_source_actor_try_send_protocol_id(
    OresSourceActorId id, const uint8_t* bytes, uint64_t length);
int oreslang_source_actor_try_pop_protocol_receipt_id(
    OresSourceActorId id, uint8_t* out, uint64_t capacity);
int oreslang_source_actor_complete_protocol_send_id(OresSourceActorId id, int admitted);

/* Returns 1 on admitted message, 0 for invalid/revoked/closed/full.
 * The compiler can use the fail-stop variant until Result lowering exists. */
int oreslang_source_actor_try_send_id(
    OresSourceActorId actor, int64_t payload);
void oreslang_source_actor_send_id(
    OresSourceActorId actor, int64_t payload);
/* Returns 1 on first stop admission, 0 for invalid/revoked/already-stopped. */
int oreslang_source_actor_try_request_stop_id(OresSourceActorId actor);
void oreslang_source_actor_request_stop_id(OresSourceActorId actor);
/* Checked top-level physical join must never run on a native actor carrier.
 * This consumes the ID's lifetime: all subsequent operations fail closed. */
void oreslang_source_actor_join_done_id(OresSourceActorId actor);
void oreslang_source_actor_stop_id(OresSourceActorId actor);
/* Trusted outer-main ABI for a READY synchronous scalar actor. Fence new
 * admission, drain accepted DATA on its carrier, then join physical DONE. */
void oreslang_source_actor_graceful_stop_id(OresSourceActorId actor);
/* Same root CONTROL Future/continuation lifecycle as the legacy await API,
 * but the callback's argument is the original minted by-value actor ID.
 * No C void* -> i64 conversion occurs anywhere in the checked ABI. */
int oreslang_source_actor_await_ready_id_checked(
    OresSourceActorId actor,
    OresSourceActorIdContinuation continuation,
    uint64_t source_token,
    int64_t* result);
int64_t oreslang_source_actor_await_ready_id(
    OresSourceActorId actor,
    OresSourceActorIdContinuation continuation,
    uint64_t source_token);
int64_t oreslang_source_actor_await_done_id(
    OresSourceActorId actor,
    OresSourceActorIdContinuation continuation,
    uint64_t source_token);

#ifdef ORESLANG_SOURCE_ACTOR_TESTING
/* Deterministic ABA fixture only: hold one *retired* SourceActor allocation
 * and hand that exact address to the next spawn. The production runtime must
 * never retain a tombstone just to make stale handles appear safe. */
void oreslang_source_actor_test_force_address_reuse(int enabled);
uint64_t oreslang_source_actor_test_address_reuses(void);
/* Only while the group has no live actors; never allows rewinding ID space. */
void oreslang_source_actor_test_advance_next_actor_id(uint64_t candidate);
#endif

/* Nonblocking bounded one-way send. Overload currently fails closed with a
 * host error; a typed guest overload result still needs compiler lowering.
 */
void oreslang_source_actor_send(void* actor, int64_t payload);

/*
 * Compiler/runtime stop phases. request_stop is nonblocking and only asks the
 * scheduler to terminate the actor. join_done is trusted host glue: it waits
 * for physical VM completion, retires/destroys the actor heap, releases the
 * opaque SourceActor allocation, and closes an idle source-actor VM.
 *
 * Source lowering without get_done continues to call oreslang_source_actor_stop(),
 * which keeps its existing synchronous request+join behavior. get_done lowering
 * uses request_stop plus oreslang_source_actor_await_done(); the split APIs remain
 * trusted compiler/runtime capabilities, not guest-callable functions.
 */
void oreslang_source_actor_request_stop(void* actor);
void oreslang_source_actor_join_done(void* actor);
void oreslang_source_actor_stop(void* actor);

/*
 * Restricted compiler-generated await slice:
 *   await actor.get_ready();
 *
 * The trusted host arranges one root CONTROL suspension turn, tears down that
 * worker stack, then a NativeActorFuture admits exactly one root CONTROL resume
 * turn. The persisted OresNativeSuspensionLink carries logical ancestry between
 * those turns; no native stack pointer is retained.
 *
 * The continuation runs on the root actor lane and must not synchronously call
 * source_actor_stop. The outer trusted main performs stop after this function
 * returns. source_token is a compiler-provided source offset/site identifier.
 */
int64_t oreslang_source_actor_await_ready(
    void* actor,
    OresSourceActorContinuation continuation,
    uint64_t source_token);

/* Host/runtime projection of the same readiness observer. Returns READY or
 * TERMINATED_BEFORE_READY; the continuation runs only on READY. The compiler
 * wrapper above remains fail-closed until typed ActorTerminated propagation is
 * lowered for source await. */
int oreslang_source_actor_await_ready_checked(
    void* actor,
    OresSourceActorContinuation continuation,
    uint64_t source_token,
    int64_t* result);

/*
 * Restricted compiler-generated terminal await slice:
 *   stop! actor;
 *   await actor.get_done();
 *
 * The stop request has already been admitted before this call. The trusted
 * outer host, never an actor carrier, waits for the target's physical terminal
 * ACK. A root CONTROL suspension/resume pair preserves logical ancestry; the
 * target actor heap and opaque SourceActor are reclaimed only after the resumed
 * continuation has completed.
 */
int64_t oreslang_source_actor_await_done(
    void* actor,
    OresSourceActorContinuation continuation,
    uint64_t source_token);

/*
 * Active only while a compiler-generated source continuation is executing.
 * These hooks let throw/raise/panic rendering attach the live logical ancestry
 * without exposing a native stack pointer or runtime store object.
 */
int oreslang_source_actor_current_execution_handle(
    OresNativeExecutionHandle* out);
int oreslang_source_actor_snapshot_current_trace(
    OresNativeExecutionTraceFrame* execution_frames,
    size_t execution_capacity,
    OresNativeContinuationTraceFrame* continuation_frames,
    size_t continuation_capacity,
    OresNativeLogicalTraceResult* out);

#ifdef __cplusplus
}
#endif
