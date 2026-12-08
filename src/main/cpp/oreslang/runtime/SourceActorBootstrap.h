#pragma once
#include "oreslang/runtime/ActorOwnedI64Heap.h"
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
 * A suspended receiver settles only on WAKE; STOP instead abandons its
 * retained receipt after physical frame cleanup. Failed turns count as
 * processed but never as successful results.
 */
#define ORES_SOURCE_ACTOR_FAILURE_FRAME UINT64_C(0xA7700001)
#define ORES_SOURCE_ACTOR_FAILURE_TASK UINT64_C(0xA7700002)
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
/* Compiler-backed guest harness: read only completed DATA deliveries.
 * Test-only, never linked as a guest-callable source runtime capability.
 * Valid until trusted outer stop/join releases the opaque actor ref. */
uint64_t oreslang_source_actor_test_processed(void* actor);
/* Deterministic cancellation-race fixture. Pause only a test-built actor
 * interpreter after a slow-path admission, not any production carrier. */
void oreslang_source_actor_test_hold_scalar_checkpoint(int hold);
int oreslang_source_actor_test_scalar_checkpoint_entered(void);
uint64_t oreslang_source_actor_test_scalar_checkpoint_count(void* actor);
uint64_t oreslang_source_actor_test_scalar_dispatched_steps(void* actor);
/* Test-only nested interpreter entry mutation: cannot steal live PC/locals. */
void oreslang_source_actor_test_reenter_scalar_vm_once(void);
/* Atomic count of priority supervisor terminal notices processed on the
 * root actor CONTROL lane; useful for exact once-delivery test receipts. */
uint64_t oreslang_source_actor_test_terminal_notices(void);
uint64_t oreslang_source_actor_test_panic_notices(void);
uint64_t oreslang_source_actor_test_stopped_notices(void);
uint64_t oreslang_source_actor_test_last_panic_code(void);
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
OresSourceActorId oreslang_source_actor_spawn_task_id(
    OresSourceActorInit initializer,
    OresSourceActorTaskBody body, OresSourceActorTaskResume resume,
    uint64_t fields);
/* Compiler-owned immutable plan lives with the code image. */
OresSourceActorId oreslang_source_actor_spawn_planned_task_id(
    OresSourceActorInit initializer, OresSourceActorTaskBody body,
    OresSourceActorTaskResume resume, uint64_t fields,
    const OresSourceActorTaskStep* steps, uint64_t step_count);
int oreslang_source_actor_ready_status_id(OresSourceActorId actor);
/* Trusted outer host only; returns READY, TERMINATED_BEFORE_READY, or -1
 * for invalid/stale ID, actor carrier, join-claimed, or observer limit.
 * Never use as a guest Future or asynchronous actor operation. */
int oreslang_source_actor_wait_ready_blocking_id(OresSourceActorId actor);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
unsigned oreslang_source_actor_test_blocking_ready_waiters(OresSourceActorId actor);
int oreslang_source_actor_test_join_claimed(OresSourceActorId actor);
#endif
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

/* Compiler-only restricted scalar frame ABI. The runtime grants exactly one
 * physical actor callback turn after validating the native actor heap owner.
 * A source-compiled synchronous on_message places its parameter, cached
 * fields and owned scalar locals into separate actor-incarnation-owned
 * 64-KiB native frame bytes. Direct access is restricted to slots 0..31;
 * the interpreter owns the remaining storage. This is not an
 * arbitrary guest pointer API and MUST NOT be exposed by the parser/imports.
 * The slot pointer is valid only until the current actor callback returns;
 * no async/capture/return of the pointer is permitted. Native recursion or
 * C/FFI stack overflow is NOT contained by this logical scalar storage.
 */
int64_t* oreslang_source_actor_frame_i64_slot(
    uint64_t domain, uint64_t epoch, uint64_t slot);
/* Host-only negative-check API, never callable from guest source. On failure
 * output is cleared to NULL and no pointer authority is returned. */
int oreslang_source_actor_frame_i64_slot_checked(
    uint64_t domain, uint64_t epoch, uint64_t slot, int64_t** output);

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
 *   stop actor;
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
