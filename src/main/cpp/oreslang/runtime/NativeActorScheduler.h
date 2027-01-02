#pragma once
#include <stddef.h>
#include <stdint.h>
#include "oreslang/runtime/NativeExecutionContext.h"
typedef struct OresNativePhysicalTurnGate OresNativePhysicalTurnGate;
#ifdef __cplusplus
extern "C" {
#endif
typedef struct OresNativeActorScheduler OresNativeActorScheduler;
struct OresTimerWheel;
struct OresTimerWheelStorage;
/* uint32_t intrusive queue indices support bounded million-slot schedulers. */
enum { ORES_NATIVE_SCHEDULER_MAX_ACTORS = 1 << 20 };
typedef struct {
    uint64_t scheduler_domain;
    uint64_t actor_slot;
    uint64_t generation;
} OresNativeActorRef;

/* Native scheduler-owned continuation wake escrow. Each producer actor has a
 * finite, preallocated pool, separate from DATA and supervisor CONTROL. This
 * is a trusted host ABI: source guest programs cannot mint wake tickets.
 * Source-level send_async lowering and physical message loans are NOT supplied
 * by these scheduling primitives alone.
 */
enum { ORES_NATIVE_WAKE_CREDITS_PER_ACTOR = 8 };
/* Runtime-owned actor Task turns are queued separately from DATA/CONTROL.
 * Fixed per-actor capacity, allocated only when on_task is configured.
 * This host ABI does not itself enable source-language TaskExpr lowering. */
enum { ORES_NATIVE_TASK_SLOTS_PER_ACTOR = 8 };
typedef enum {
    ORES_NATIVE_WAKE_READY = 1,
    ORES_NATIVE_WAKE_CANCELLED = 2,
    ORES_NATIVE_WAKE_FAILED = 3
} OresNativeWakeOutcome;
/* Candidate semantic reason IDs (atto-spec#429). Not profiler wire tags.
 * Metadata does not grant wake authority or imply an observed guest park. */
typedef enum {
    ORES_NATIVE_REASON_NONE = 0, ORES_NATIVE_REASON_FUTURE_WAIT = 1,
    ORES_NATIVE_REASON_CHANNEL_WAIT = 2, ORES_NATIVE_REASON_IO_WAIT = 3,
    ORES_NATIVE_REASON_TIMER_WAIT = 4, ORES_NATIVE_REASON_ACTOR_WAIT = 5,
    ORES_NATIVE_REASON_LOCK_WAIT = 6, ORES_NATIVE_REASON_RESOURCE_WAIT = 7,
    ORES_NATIVE_REASON_BACKPRESSURE = 8, ORES_NATIVE_REASON_COOPERATIVE_YIELD = 9,
    ORES_NATIVE_REASON_DEBUGGER_PAUSE = 10, ORES_NATIVE_REASON_TASK_JOIN = 11,
    ORES_NATIVE_REASON_SELECT_WAIT = 12, ORES_NATIVE_REASON_UNKNOWN_WAIT = 13
} OresNativeSuspensionReason;
typedef struct {
    OresNativeActorRef producer;
    OresNativeActorRef target;
    uint64_t slot; /* per-producer preallocated wake slot, zero-based */
    uint64_t slot_generation;
    uint64_t continuation_slot;
    uint64_t continuation_generation;
    uint64_t code_generation;
    uint64_t descriptor_generation;
} OresNativeWakeTicket;
typedef enum {
    ORES_NATIVE_WAKE_INVALID = 0,
    ORES_NATIVE_WAKE_PUBLISHED = 1,
    ORES_NATIVE_WAKE_PRODUCER_RETIRED = 2,
    ORES_NATIVE_WAKE_TARGET_RETIRED = 3
} OresNativeWakePublishStatus;

typedef enum {
    ORES_NATIVE_TERMINATION_STOPPED = 1,
    ORES_NATIVE_TERMINATION_RUNTIME_RETIRED = 2
} OresNativeActorTerminationKind;

typedef struct {
    OresNativeActorRef actor;
    OresNativeActorTerminationKind kind;
    uint64_t accepted_user_messages;
    uint64_t processed_user_messages;
    uint64_t abandoned_user_messages;
    uint64_t abandoned_control_messages;
} OresNativeActorTerminalState;
#ifdef ORES_NATIVE_COVERAGE_LIFECYCLE_V1
#include "oreslang/runtime/NativeCoverageLifecycleV1.h"
/* Opt-in trusted host census, not guest coverage. Configure before any spawn,
 * with a bounded lifetime (not live-slot) quota. Allocates only at bootstrap. */
int ores_native_actor_scheduler_coverage_configure_v1(
    OresNativeActorScheduler* s, size_t lifetime_capacity,
    const uint8_t map[32], const uint8_t session[32]);
int ores_native_actor_scheduler_coverage_freeze_v1(OresNativeActorScheduler* s);
OresCoverageLifecycleStatusV1 ores_native_actor_scheduler_coverage_snapshot_v1(
    OresNativeActorScheduler* s, OresCoverageLifecycleReportV1* out);
OresCoverageLifecycleStatusV1 ores_native_actor_scheduler_coverage_publish_v1(
    OresNativeActorScheduler* s, OresCoverageLifecycleReportV1* out);
#endif
enum { ORES_NATIVE_CONTROL_PANIC = 1, ORES_NATIVE_CONTROL_CANCELLED = 2,
       ORES_NATIVE_CONTROL_STOPPED = 3 };
typedef struct {
    uint64_t kind;
    OresNativeActorRef child;
    uint64_t failure_code;
    uint64_t correlation;
} OresNativeActorTerminalFailure;
/* Typed terminal failure is copied into the reserved parent CONTROL slot.
 * A supervisor handler runs only on the parent's single logical actor lane.
 */
typedef void (*OresNativeActorPanicFn)(
    void* ctx, size_t parent_actor, OresNativeActorTerminalFailure failure);
/* Explicit *native host* actor lifecycle, not compiler-lowered source spawn.
 * Spawning activates one preallocated actor slot; reuse requires the separate
 * trusted leaf reclamation gate. No ambient cross-actor mutable references.
 */
/* Trusted host-only pre-admission wiring. Must be called before the first
 * actor message/carrier starts. Gate outlives this scheduler and is released
 * after its last callback finishes. A NULL gate leaves legacy dispatch intact. */
int ores_native_actor_scheduler_configure_turn_gate(
    OresNativeActorScheduler* scheduler, OresNativePhysicalTurnGate* gate);
/* Wake idle carriers that lost a cross-domain permit race, including while
 * the scheduler is retiring and still has admitted work to drain. Trusted
 * VM-only call; not a guest CONTROL message. */
void ores_native_actor_scheduler_signal_turn_gate(OresNativeActorScheduler* scheduler);
OresNativeActorRef ores_native_actor_scheduler_spawn(
    OresNativeActorScheduler* scheduler, size_t actor_slot);
/* Trusted host spawn with an immutable, incarnation-scoped DATA receive
 * limit. One retains the serial permit across suspension; a larger limit
 * permits independent DATA invocations while others are retained. Physical
 * callbacks still hold the lane's exclusive execution lease. */
OresNativeActorRef ores_native_actor_scheduler_spawn_with_receive_limit(
    OresNativeActorScheduler* scheduler, size_t actor_slot, size_t receive_limit);
/* Optional Java-parity physical admission: initialize one native pthread and
 * wait for its scheduler-loop receipt BEFORE publishing the first ActorRef.
 * Idle actors reuse that worker; independent runnable lanes grow on demand
 * within the configured bound. Failed pthread creation does not consume
 * the actor slot. Metadata-only spawn() is retained for host integrations. */
OresNativeActorRef ores_native_actor_scheduler_spawn_ready(
    OresNativeActorScheduler* scheduler, size_t actor_slot);
/* VM-internal trusted host gate: exact retired supervised leaf, acknowledged
 * terminal CONTROL, no physical work/loans/waiters. Caller must authenticate
 * external finalization and serialize registration. No TASK/WAKE support. */
int ores_native_actor_scheduler_reclaim_supervised_leaf_v1(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
/* Trusted normal-STOP leaf reclamation from the bound supervisor's currently
 * authenticated CONTROL turn. Requires empty WAKE/retained DATA escrow, no
 * tasks or children, and no physical owner or waiters. The trusted caller
 * completes external actor heap/frame finalization before invoking this gate. */
int ores_native_actor_scheduler_reclaim_stopped_leaf_v1(
    OresNativeActorScheduler* scheduler, OresNativeActorRef supervisor, OresNativeActorRef actor);
/* The same for a scheduler with tasks, whose host keeps its own record of which
 * actors have ended and calls this from any turn but the actor's own. The host
 * has finished the actor's heap and frames and holds no wake ticket of it.
 * Returns 1 when the slot can be spawned again under a new generation, -1 when
 * only the end of the actor's last turn is still to come, and 0 otherwise. */
int ores_native_actor_scheduler_reclaim_ended_leaf_v1(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
/* Send succeeds only after atomic admission to a live, generation-matched
 * actor mailbox. It does NOT promise execution or successful processing.
 * No guest callback, blocking wait, or memory allocation occurs here.
 * Cross-process admission cannot be inferred from an IPC write: callers must
 * obtain a remote mailbox receipt before reporting ACCEPTED.
 */
typedef enum {
    ORES_NATIVE_SEND_ACCEPTED = 0,
    ORES_NATIVE_SEND_INVALID_REF = 1,
    ORES_NATIVE_SEND_TERMINATED = 2,
    ORES_NATIVE_SEND_MAILBOX_FULL = 3,
    ORES_NATIVE_SEND_RESOURCE_EXHAUSTED = 4,
    ORES_NATIVE_SEND_TRANSPORT_UNAVAILABLE = 5,
    ORES_NATIVE_SEND_UNHEALTHY = 6
} OresNativeSendStatus;

/* The trusted host may change ordinary DATA admission for a live incarnation.
 * This does not stop an actor, revoke accepted mail, or block trusted CONTROL.
 * A panic fence and retirement always win. No calls from actor callbacks.
 * Neither host entry point is a guest instruction. */
typedef enum {
    ORES_NATIVE_HEALTH_UNKNOWN = 0,
    ORES_NATIVE_HEALTH_HEALTHY,
    ORES_NATIVE_HEALTH_DEGRADED,
    ORES_NATIVE_HEALTH_UNHEALTHY
} OresNativeActorHealth;
int ores_native_actor_scheduler_set_data_health(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor, OresNativeActorHealth health);
/* Only the trusted caller that approved THIS message for restricted delivery
 * may use this path. It admits healthy or degraded lanes, subject to all
 * normal capacity, generation, and terminal checks. A receipt is mandatory. */
OresNativeSendStatus ores_native_actor_scheduler_try_send_restricted_receipted(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor, uint64_t payload,
    uint64_t* out_sequence);

OresNativeSendStatus ores_native_actor_scheduler_try_send(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor, uint64_t payload);
/* Trusted runtime continuation admission from a physical actor DATA, WAKE
 * or runnable continuation turn only (never CONTROL or foreign producers).
 * Payload is an opaque runtime-owned continuation handle, not guest data.
 * Returns immediately; no inline execution, new pool, or blocking await.
 * STOP rejects new admission and routes previously queued continuations to
 * on_task_cancel instead of on_task. The callback owns handle reclamation.
 * There is deliberately no external-producer entry point: producer events
 * must first enter through an authenticated native WAKE ticket.
 * The compiler does not yet lower TaskExpr to this runtime API. */
typedef enum {
    ORES_NATIVE_TASK_ACCEPTED = 0,
    ORES_NATIVE_TASK_INVALID_ACTOR = 1,
    ORES_NATIVE_TASK_FOREIGN_CARRIER = 2,
    ORES_NATIVE_TASK_STOPPED = 3,
    ORES_NATIVE_TASK_MAILBOX_FULL = 4,
    ORES_NATIVE_TASK_RESOURCE_EXHAUSTED = 5,
    ORES_NATIVE_TASK_NOT_CONFIGURED = 6
} OresNativeTaskAdmissionStatus;
OresNativeTaskAdmissionStatus ores_native_actor_scheduler_try_schedule_task(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
    uint64_t task_handle);
/* Runnable handoff of the current activation. One pending handle per actor,
 * dispatched through the TASK callbacks. Contested turns alternate with DATA
 * while CONTROL, WAKE and independently admitted tasks retain priority. */
OresNativeTaskAdmissionStatus ores_native_actor_scheduler_try_schedule_cooperation(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
    uint64_t continuation_handle);
/* Trusted host-only admission receipt. On ACCEPTED, returns the exact native
 * DATA sequence minted under the scheduler lock for this target incarnation.
 * On denial, out_sequence is set to 0; NULL is invalid. This is not a guest
 * serializable capability or a handler-completion acknowledgement.
 * The source-target typed transport binds this to its opaque descriptor to
 * prevent cross-mail ticket substitution or replay. */
OresNativeSendStatus ores_native_actor_scheduler_try_send_receipted(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
    uint64_t payload, uint64_t* out_sequence);
/* Compatibility API: 1 iff accepted, 0 otherwise. Prefer typed try_send. */
int ores_native_actor_scheduler_send(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor, uint64_t payload);
int ores_native_actor_scheduler_stop(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
/* Seal user DATA immediately while preserving an already-active turn and
 * lifecycle CONTROL. Queued DATA is abandoned with terminal accounting. */
int ores_native_actor_scheduler_stop_sealed(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
/*
 * Trusted runtime external-resource loan. Retain linearizes against STOP under
 * the scheduler lock; a successful retain delays terminal publication and
 * get_done until the exact incarnation releases it. Release remains valid
 * after STOP but stale/recycled ActorRefs fail closed.
 */
int ores_native_actor_scheduler_retain_resource(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
int ores_native_actor_scheduler_release_resource(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
/* Nonblocking host readiness/termination observations. Source-level
 * get_ready()/get_done() must return futures when compiler lowering exists.
 */
int ores_native_actor_scheduler_poll_ready(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
int ores_native_actor_scheduler_poll_done(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
int ores_native_actor_scheduler_terminal_state(
    OresNativeActorScheduler* scheduler,
    OresNativeActorRef actor,
    OresNativeActorTerminalState* output);
/* Trusted external supervisor barrier: block only the host caller until
 * the selected stopped actor drains. This is NOT a guest await/Future;
 * never invoke it on a scheduler worker/actor carrier. */
int ores_native_actor_scheduler_wait_done(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
/* Handler runs on the scheduler worker pool, never on the submitting carrier.
 * At most one callback executes per actor, across all worker threads.
 * The actor index is a scheduler-local slot, not a cross-tenant capability.
 */
typedef void (*OresNativeActorTaskFn)(void* ctx, size_t actor_index, uint64_t payload);
/* Authenticated, bounded DATA completion ownership for guest handlers that
 * suspend after the native DATA callback returns. The immutable ticket names
 * the exact admitted message and retired actor incarnation. Keeping a ticket
 * retains its mailbox credit AND global outstanding accounting. It does NOT
 * hold an OS carrier or grant a right to enter actor guest state.
 *
 * Only the currently executing DATA callback may retain its own envelope.
 * A later authenticated actor callback may settle an already-deferred ticket,
 * after the guest handler has physically exited (complete) or proven cleanup
 * has physically retired its frame (abandon). Neither API is callable from
 * timer/Future completion threads. No callback/heap allocation on the path.
 *
 * These are opt-in host integration primitives; compiler-created .ores async
 * frames and a complete actor-local dispatcher are separate requirements.
 */
typedef struct {
    OresNativeActorRef actor;
    uint64_t slot;
    uint64_t slot_generation;
    uint64_t execution_id;
} OresNativeRetainedDataTicket;
int ores_native_actor_scheduler_retain_current_data(
    OresNativeActorScheduler* scheduler, OresNativeRetainedDataTicket* out);
int ores_native_actor_scheduler_is_current_retained_data(
    OresNativeActorScheduler* scheduler, OresNativeRetainedDataTicket ticket);
int ores_native_actor_scheduler_complete_retained_data(
    OresNativeActorScheduler* scheduler, OresNativeRetainedDataTicket ticket);
int ores_native_actor_scheduler_abandon_retained_data(
    OresNativeActorScheduler* scheduler, OresNativeRetainedDataTicket ticket);
/* Optional bootstrap-only STOP cleanup for each suspended logical handler. Cleanup receives an authenticated actor lease and an
 * exact retained DATA ticket, but is not a normal guest message. Return 1
 * only AFTER the guest frame, borrows and continuations have physically
 * unwound. Scheduler then acknowledges abandonment under that same lease.
 * Return 0 to quarantine the actor without falsely reporting DONE.
 *
 * Installing this callback before any work lets retain_current_data reserve
 * the eventual cleanup execution ID before suspension; STOP merely activates
 * the preallocated credit, even when no other CONTROL/WAKE was admitted.
 * No cleanup callback is ever invoked on a timer/producer thread.
 */
typedef int (*OresNativeActorRetainedCleanupFn)(
    void* ctx, size_t actor_index, OresNativeRetainedDataTicket ticket);
int ores_native_actor_scheduler_configure_retained_cleanup(
    OresNativeActorScheduler* scheduler,
    OresNativeActorRetainedCleanupFn callback);
int ores_native_actor_scheduler_retained_cleanup_failed(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);

/* Diagnostic only. Retained tokens block STOP/terminal/quiescence and may
 * require a separate trusted cleanup turn. Never infer physical quiescence
 * from STOP alone. */
size_t ores_native_actor_scheduler_retained_data_count(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
/* Messages that wait in the actor's mailbox or whose receive has not ended. */
size_t ores_native_actor_scheduler_data_load(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
/* From the actor's own turn: while on, no further DATA turn starts until every
 * retained receive has ended. Messages wait in order, and receives that have
 * begun still resume. An actor changes its code at the turn that follows. */
int ores_native_actor_scheduler_drain_receives(
    OresNativeActorScheduler* scheduler, int drain);

typedef void (*OresNativeActorWakeFn)(
    void* ctx, size_t actor_index, OresNativeWakeTicket ticket,
    OresNativeWakeOutcome outcome);
/* One reserved CONTROL message per actor, independent of normal-mail
 * capacity; only an admitted actor lane may invoke the CONTROL handler.
 * CONTROL callbacks never run on a failed child's carrier by direct call.
 */
/* Variant with a dedicated continuation wake callback. The callback is
 * dispatched under the producer's authenticated single-flight actor claim,
 * never inline from completion, admission or cancellation threads. */
OresNativeActorScheduler* ores_native_actor_scheduler_open_with_wakes(
    size_t actor_count, size_t per_actor_capacity, size_t workers,
    OresNativeActorTaskFn on_message, OresNativeActorTaskFn on_control,
    OresNativeActorPanicFn on_panic, OresNativeActorWakeFn on_wake, void* ctx);
/* Scheduler-lock protocol, fixed at open.
 * PRIORITY_INHERIT (default for every legacy constructor): bounded priority
 *   inversion, required by hard-RT admission. On Linux every *contended*
 *   acquire is kernel-arbitrated (FUTEX_LOCK_PI, no user-space spinning), so
 *   heavy producer/carrier contention costs ~25x in throughput.
 * THROUGHPUT: plain (glibc: adaptive-spin) mutex. No priority inheritance:
 *   priority_inheritance_enabled() reports 0, so hard-RT admission that
 *   requires it fails closed. Use for general-purpose domains only. */
typedef enum {
    ORES_NATIVE_SCHEDULER_LOCK_PRIORITY_INHERIT = 0,
    ORES_NATIVE_SCHEDULER_LOCK_THROUGHPUT = 1
} OresNativeSchedulerLockProtocol;
typedef struct {
    size_t actor_count;
    size_t per_actor_capacity;
    size_t workers;
    OresNativeActorTaskFn on_message;  /* required */
    OresNativeActorTaskFn on_control;  /* optional */
    OresNativeActorPanicFn on_panic;   /* optional */
    OresNativeActorWakeFn on_wake;     /* optional; enables wake escrow */
    void* ctx;
    OresNativeSchedulerLockProtocol lock_protocol;
    /* Optional paired callbacks. on_task runs only for an admitted live
     * actor Task; on_task_cancel handles admitted Tasks after STOP or PANIC.
     * Both run under the exact actor's single-writer physical carrier claim.
     * Pairing is mandatory: silently dropping cleanup after STOP is unsafe. */
    OresNativeActorTaskFn on_task;
    OresNativeActorTaskFn on_task_cancel;
} OresNativeActorSchedulerOptions;
/* Superset of every open_* variant. Returns NULL for invalid options,
 * including an unknown lock protocol. */
OresNativeActorScheduler* ores_native_actor_scheduler_open_with_options(
    const OresNativeActorSchedulerOptions* options);
/* Trusted host debug mode for one scheduler domain. Requires workers == 1
 * and creates no pthreads. Use spawn(), then admit initial work. The opening
 * thread must call run_on_caller() once, outside any scheduler turn, to service
 * that queue until retirement and physical drain. Other threads may submit
 * as usual. The caller uses the same DATA, CONTROL, WAKE and TASK dispatch.
 * The optional hook runs without the scheduler lock or guest authority after
 * a completed turn. It must not wait on work remaining in this scheduler.
 * Prestart, spawn_ready, CPU pinning, FIFO and shared turn gates are unavailable.
 */
typedef void (*OresNativeActorAfterTurnFn)(void* context);
OresNativeActorScheduler* ores_native_actor_scheduler_open_on_caller(
    const OresNativeActorSchedulerOptions* options);
int ores_native_actor_scheduler_run_on_caller(
    OresNativeActorScheduler* scheduler, OresNativeActorAfterTurnFn after_turn, void* context);
OresNativeActorScheduler* ores_native_actor_scheduler_open_typed_control(
    size_t actor_count, size_t per_actor_capacity, size_t workers,
    OresNativeActorTaskFn on_message, OresNativeActorTaskFn on_future,
    OresNativeActorPanicFn on_panic, void* ctx);
OresNativeActorScheduler* ores_native_actor_scheduler_open_control(
    size_t actor_count, size_t per_actor_capacity, size_t workers,
    OresNativeActorTaskFn on_message, OresNativeActorTaskFn on_control, void* ctx);
/* Trusted host-only immutable child-parent reservation: before the first
 * child DATA message, bind one live incarnation to its supervisor. The
 * scheduler preallocates one terminal receipt per actor at creation.
 */
int ores_native_actor_scheduler_bind_supervisor(
    OresNativeActorScheduler* scheduler,
    OresNativeActorRef parent, OresNativeActorRef child);
/* A distinct bound child publishes one typed terminal failure into its
 * preallocated receipt; parent CONTROL owns the eventual single-flight
 * delivery/ack even under a saturated USER mailbox. No manual retry is
 * required for an already-admitted terminal receipt. Duplicates, stale,
 * foreign, unbound and wrong-parent refs are rejected. Trusted host ABI.
 * Valid bound PANIC closes new child DATA even if CONTROL delivery cannot
 * be reserved. Queued DATA is abandoned with terminal accounting.
 * Already claimed turns retain their settlement obligations.
 */
/* Reserve the exact future delivery credit BEFORE registering a bounded
 * pending mailbox producer. All worker pthreads are made serviceable during
 * reservation, so transfer->publish cannot fail on late worker creation.
 * target/continuation/descriptor identities are immutable ABA fences.
 * A reserved or transferred ticket blocks producer physical DONE; it does not
 * occupy the supervisor CONTROL slot or the USER mailbox.
 *
 * The mailbox-accounting lock must serialize TRANSFER with mailbox credit
 * handoff and cancellation. Only live SAME-SCHEDULER target incarnations
 * are admitted: a foreign-scheduler target requires a distinct verified
 * cross-scheduler bridge protocol and is currently rejected at RESERVE.
 * A bound PANIC blocks new reservations and transfers in either role.
 * Scheduler-owned waits are detached. External owners must still cancel
 * reserved tickets or settle transferred tickets. A late publication
 * reports PRODUCER_RETIRED or cancels delivery for a fenced target.
 * A READY producer wake not yet claimed at panic settles without guest
 * dispatch. Retained frames require trusted cleanup or remain quarantined.
 * TRANSFER revalidates the exact local target incarnation so STOP cannot
 * become a false admission; a stopped/stale target and retired ticket fail
 * closed. Wake mutation APIs fail closed for schedulers without wake support.
 * No guest/user callback runs in these functions.
 */
/* Trusted metadata-only bootstrap, before any actor incarnation exists.
 * Retain the default eight credits unless a bounded source host requests
 * extra continuation slots (8..512). No guest authority to change the quota. */
int ores_native_actor_scheduler_configure_wake_credits(
    OresNativeActorScheduler* scheduler, size_t credits);
int ores_native_actor_scheduler_configure_task_slots(
    OresNativeActorScheduler* scheduler, size_t slots);

int ores_native_actor_scheduler_reserve_wake(
    OresNativeActorScheduler* scheduler, OresNativeActorRef producer,
    OresNativeActorRef target, uint64_t continuation_slot,
    uint64_t continuation_generation, uint64_t code_generation,
    uint64_t descriptor_generation, OresNativeWakeTicket* out);
/* Verifies a ticket is currently RESERVED in this scheduler's own wake
 * credit table and was reserved during the current authenticated DATA-mail
 * turn with this original mail ordinal. False for copied/old tickets,
 * foreign producers, generic callbacks, other mails or STOP. This is
 * trusted-host capture-only; it does not grant authority at resume. */
int ores_native_actor_scheduler_current_data_issued_wake(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket,
    uint64_t expected_original_mail);
int ores_native_actor_scheduler_transfer_wake(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
/* Cancellation succeeds only while still RESERVED (not transferred). */
int ores_native_actor_scheduler_cancel_wake(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
/* Explicit rollback for an aborted transfer before envelope publication.
 * This is NOT late producer cancellation and must settle the send as failed. */
int ores_native_actor_scheduler_abort_transferred_wake(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
/* After TRANSFER, PUBLISH is allocation-free and capacity-infallible.
 * If the producer STOPs, return PRODUCER_RETIRED and release its loan: no
 * guest callback runs. If the separate local target STOPs after TRANSFER,
 * return TARGET_RETIRED and queue exactly one CANCELLED wake on the still-
 * live producer's authenticated actor lane, allowing it to unwind retained
 * frames and release loans. This producer wake increments internal accepted/
 * completed execution accounting; it is NOT successful target delivery.
 * A target STOP after PUBLISH is a later event, and a PUBLISHED return alone
 * is never proof of remote/destination mailbox delivery. On all terminal
 * outcomes the caller must settle the target send descriptor as failed. */
OresNativeWakePublishStatus ores_native_actor_scheduler_publish_wake(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket,
    OresNativeWakeOutcome outcome);
int ores_native_actor_scheduler_is_current_wake(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
/* Exact scheduler-issued WAKE ticket, READY outcome, current physical
 * producer claim and RUNNING phase are all required. CANCELLED/FAILED wakes
 * and STOPPING cleanup return 0. Does not confer request identity by itself:
 * trusted source admission must snapshot the originating DATA-mail receipt
 * into an owned continuation before suspension. */
int ores_native_actor_scheduler_is_current_ready_wake(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
/* TIMERS phase of the canonical carrier loop (contracts/v1/TIMER_ENGINE_V1.md).
 * configure_timers: bootstrap-only, once, on a scheduler opened with wakes;
 * preallocates a timer wheel of `capacity` deadlines. Returns 0 otherwise.
 * arm_wake_timer: attach a monotonic deadline to a TRANSFERRED wake ticket
 * (typically target == producer, i.e. a self-resume such as sleep/timeout).
 * An unrepresentable absolute deadline returns 0 without arming a timer.
 * On expiry a carrier publishes it READY on the producer's actor lane; no
 * extra thread, no guest code on the timer path, nothing allocated. While
 * timers are pending, every dispatch iteration polls due deadlines and at
 * most one idle carrier parks with a timeout equal to the next deadline.
 * cancel_wake_timer: returns 1 only if it beat expiry, and then publishes the
 * wake CANCELLED instead, so the continuation sees exactly one outcome.
 * An explicit publish_wake/abort_transferred_wake disarms the timer; STOP or
 * retire releases timer-owned wake loans immediately (no guest callback). */
int ores_native_actor_scheduler_configure_timers(
    OresNativeActorScheduler* scheduler, uint32_t capacity);
/* Trusted bootstrap alternative: borrows both the wheel object and its arrays.
 * The caller must exclusively retain all storage until successful scheduler
 * destruction. No direct wheel access while configured. Fresh or destroyed
 * wheel only; no handles survive reuse. Does not claim pthread internals are
 * allocation-free. Failed configuration does not transfer ownership. */
int ores_native_actor_scheduler_configure_timers_with_storage(
    OresNativeActorScheduler* scheduler, struct OresTimerWheel* wheel,
    const struct OresTimerWheelStorage* storage);
int ores_native_actor_scheduler_arm_wake_timer(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket, uint64_t delay_ns);
/* Trusted host monotonic time since this scheduler's timer configuration.
 * Epochs must be sampled from this scheduler; they are not wall-clock timestamps.
 * A periodic wake arms the latest due release or the next future release, with
 * skipped count, using the existing transferred ticket. No implicit repeat.
 * Output remains unchanged on denial. No guest callback or new allocation. */
int ores_native_actor_scheduler_timer_clock(
    OresNativeActorScheduler* scheduler, uint64_t* out_ns);
int ores_native_actor_scheduler_arm_periodic_wake(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket,
    uint64_t epoch_ns, uint64_t period_ns, uint64_t last_index,
    uint64_t* out_index, uint64_t* out_skipped);
/* Latest due index at exact successful timer WAKE claim, stable in callback.
 * Arm outputs retain original plan. Generic READY, I/O, cancellation and stale
 * tickets cannot authorize this observation. Output unchanged on denial. */
int ores_native_actor_scheduler_current_periodic_release(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket,
    uint64_t* out_index, uint64_t* out_skipped);
int ores_native_actor_scheduler_cancel_wake_timer(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
size_t ores_native_actor_scheduler_pending_timers(OresNativeActorScheduler* scheduler);
/* DATA messages that one actor can hold. Fixed when the scheduler opens. */
size_t ores_native_actor_scheduler_mailbox_capacity(const OresNativeActorScheduler* scheduler);
/* I/O PARK of the canonical carrier loop (contracts/v1/CONTROL_LOOP_V1.md).
 * configure_io: bootstrap-only, once, on a scheduler opened with wakes;
 * creates the poller (epoll+eventfd on Linux, kqueue+EVFILT_USER on Darwin/
 * FreeBSD; returns 0 elsewhere) and preallocates `capacity` watches.
 * arm_wake_io: attach a one-shot readiness watch for `fd` (one watch per fd)
 * to a TRANSFERRED wake ticket. On readiness a carrier publishes the wake
 * READY on the producer's lane; during that WAKE turn
 * current_wake_io_events() returns the delivered ORES_NATIVE_IO_* mask.
 * A ticket may also carry a timer (read-with-deadline): the first to fire
 * disarms the other, and a timer outcome reports an I/O mask of 0.
 * The idle keeper carrier blocks in the poller with the next timer deadline
 * as timeout; busy carriers poll nonblocking at most every 250 us. No extra
 * thread, no allocation after configure, never guest code on this path.
 * cancel_wake_io: returns 1 only if it beat readiness, then publishes the
 * wake CANCELLED. STOP/retire deregister and release I/O-owned wake loans.
 * The caller owns fd and must keep it open and O_NONBLOCK through the
 * last retry (including via aliases). Both of these arm functions
 * (arm_wake_io, arm_wake_io_timeout) reject blocking descriptors without
 * modifying flags or consuming the transferred ticket.
 * In the producer's own turn the socket is registered after the scheduler's
 * lock is free. So only that turn, or a later one, may close fd. */
enum {
    ORES_NATIVE_IO_READABLE = 1u, ORES_NATIVE_IO_WRITABLE = 2u,
    ORES_NATIVE_IO_ERROR = 4u, ORES_NATIVE_IO_HANGUP = 8u
};
int ores_native_actor_scheduler_configure_io(
    OresNativeActorScheduler* scheduler, uint32_t capacity);
int ores_native_actor_scheduler_arm_wake_io(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket, int fd, uint32_t events);
/* Readiness only: the woken actor performs no I/O on fd because of this wake.
 * Accepts a blocking descriptor, such as inherited standard input, and never
 * changes its flags. Use arm_wake_io for any actor that reads or writes fd. */
int ores_native_actor_scheduler_arm_wake_io_observe(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket, int fd, uint32_t events);
/* Atomically attach readiness and a relative monotonic timeout to a fresh
 * transferred ticket. Both services must be configured. Failure installs
 * neither and preserves existing registrations. On success either source
 * can win immediately, even before the calling thread observes the return.
 * The actor retains fd ownership and retries nonblocking I/O on readiness. */
int ores_native_actor_scheduler_arm_wake_io_timeout(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket, int fd,
    uint32_t events, uint64_t delay_ns);
/* arm_wake_io_timeout for a socket that the caller opened O_NONBLOCK itself and
 * that no other code can change. The flag is not looked up again for each wait;
 * that system call is the only difference. Never pass a descriptor that came
 * from elsewhere: if it blocks, the retry would park a carrier. */
int ores_native_actor_scheduler_arm_wake_io_owned(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket, int fd,
    uint32_t events, uint64_t delay_ns);
/* arm_wake_io_observe with a deadline, such as for a private readiness queue
 * (epoll or kqueue) that an actor owns and only drains without waiting. */
int ores_native_actor_scheduler_arm_wake_io_observe_timeout(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket, int fd,
    uint32_t events, uint64_t delay_ns);
int ores_native_actor_scheduler_cancel_wake_io(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
/* Authenticated current WAKE only. NONE outside that callback.
 * I/O with an optional deadline keeps IO_WAIT regardless of the winner.
 * Unclassified explicit publications retain UNKNOWN_WAIT. */
OresNativeSuspensionReason ores_native_actor_scheduler_current_wake_reason(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
/* Observed scheduler wake publication -> dispatch claim, NOT guest resume
 * or park duration. Returns 0 on missing/regressing clock or invalid authority;
 * leaves output unchanged on failure. No change to public wake ticket layout. */
typedef struct {
    uint64_t published_ns;
    uint64_t claimed_ns;
} OresNativeWakeTiming;
int ores_native_actor_scheduler_current_wake_timing(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket,
    OresNativeWakeTiming* out);
/* Trusted host lowering may nominate ONE transferred wake issued in its
 * current DATA turn as the logical suspension candidate. Reservation alone
 * does not imply suspension. Observation never grants execution authority.
 * At generation-checked execution-claim release, the scheduler classifies
 * pending versus already-published under its existing publication lock.
 * No receipt is available for unmarked, stale or dropped tickets. */
typedef enum {
    ORES_NATIVE_DATA_RELEASE_PENDING = 1,
    ORES_NATIVE_DATA_RELEASE_ALREADY_PUBLISHED = 2
} OresNativeDataReleaseKind;
typedef struct {
    uint64_t released_ns;
    OresNativeDataReleaseKind kind;
} OresNativeDataReleaseObservation;
int ores_native_actor_scheduler_observe_data_suspend(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
int ores_native_actor_scheduler_current_wake_data_release(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket,
    OresNativeDataReleaseObservation* out);
/* Generalized release observation for explicitly nominated DATA, TASK or
 * READY WAKE turns. The originating execution is the physical dispatch ID
 * in this scheduler domain, not the guest's persistent logical Task ID.
 * CONTROL, cleanup, external producers and different dispatches cannot
 * nominate a ticket. The DATA-only API above remains DATA-only. */
typedef enum {
    ORES_NATIVE_RELEASE_SOURCE_DATA = 1,
    ORES_NATIVE_RELEASE_SOURCE_TASK = 2,
    ORES_NATIVE_RELEASE_SOURCE_WAKE = 3
} OresNativeReleaseSource;
typedef struct {
    OresNativeDataReleaseObservation timing;
    uint64_t originating_dispatch;
    OresNativeReleaseSource source;
} OresNativeTurnReleaseObservation;
int ores_native_actor_scheduler_observe_turn_suspend(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
int ores_native_actor_scheduler_current_wake_turn_release(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket,
    OresNativeTurnReleaseObservation* out);
uint32_t ores_native_actor_scheduler_current_wake_io_events(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
size_t ores_native_actor_scheduler_pending_io_watches(OresNativeActorScheduler* scheduler);
/* Trusted, same-domain scalar channel slots. Configure before starting any
 * carrier. A zero buffer capacity gives rendezvous; positive capacity gives
 * FIFO buffering. The compiler/runtime owns slot binding and type admission.
 *
 * An owning carrier arms a RESERVED self-ticket. Success transfers the
 * credit and either commits the operation or queues it without blocking.
 * Each channel admits up to 64 pending reads or writes. On failure the
 * caller still owns the RESERVED ticket. Pending waits may
 * share a deadline with a timer, but cannot share a kernel readiness watch.
 * Publication, cancellation, channel close and STOP share arbitration.
 * No producer thread calls guest code or keeps a pointer to its frame. */
typedef enum {
    ORES_NATIVE_CHANNEL_NONE = 0,
    ORES_NATIVE_CHANNEL_READ,
    ORES_NATIVE_CHANNEL_WRITTEN,
    ORES_NATIVE_CHANNEL_EOF,
    ORES_NATIVE_CHANNEL_CLOSED,
    ORES_NATIVE_CHANNEL_PARKED, /* returned only by a direct transfer */
    ORES_NATIVE_CHANNEL_DEADLOCK /* direct transfer in a closed scalar join */
} OresNativeChannelWakeResult;
typedef struct {
    uint64_t slot, generation, code_generation, descriptor_generation;
} OresNativeChannelContinuation;
/* An authenticated carrier commits a ready operation under the channel
 * lock. Only an unavailable open channel reserves and queues a self-WAKE.
 * PARKED transfers ownership of the wait to the scheduler. Only an
 * immediate READ modifies output. The scheduler retains no output pointer. */
OresNativeChannelWakeResult ores_native_actor_scheduler_channel_transfer_i64(
    OresNativeActorScheduler* scheduler, uint32_t channel, OresNativeActorRef actor,
    OresNativeChannelContinuation continuation, uint32_t write, int64_t input, int64_t* output);
int ores_native_actor_scheduler_configure_channels(
    OresNativeActorScheduler* scheduler, uint32_t channels, uint32_t capacity_per_channel);
int ores_native_actor_scheduler_arm_channel_read(
    OresNativeActorScheduler* scheduler, uint32_t channel, OresNativeWakeTicket ticket);
int ores_native_actor_scheduler_arm_channel_write(
    OresNativeActorScheduler* scheduler, uint32_t channel, OresNativeWakeTicket ticket, int64_t value);
int ores_native_actor_scheduler_cancel_channel_wait(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
int ores_native_actor_scheduler_close_channel(
    OresNativeActorScheduler* scheduler, uint32_t channel);
/* Claim channel close from the authenticated current turn. EOF is published
 * after its physical lease retires, so a reader can use it as a receipt. */
int ores_native_actor_scheduler_close_channel_on_turn_exit(
    OresNativeActorScheduler* scheduler, uint32_t channel);
/* Only the authenticated WAKE turn can read its committed result. A timer
 * or cancellation has result NONE. Only READ writes *out_value. */
OresNativeChannelWakeResult ores_native_actor_scheduler_current_channel_result(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket, int64_t* out_value);
/* One scope-owned logical mutex. Only the current physical actor turn may
 * enter, arm, claim or release. QUEUED admission uses a reserved self-WAKE.
 * STOP revokes queued and dormant grants; active leases retire on exit. */
typedef enum {
    ORES_NATIVE_CRITICAL_DENIED = 0,
    ORES_NATIVE_CRITICAL_ENTERED,
    ORES_NATIVE_CRITICAL_PENDING
} OresNativeCriticalEntry;
int ores_native_actor_scheduler_configure_critical(OresNativeActorScheduler* scheduler);
OresNativeCriticalEntry ores_native_actor_scheduler_try_enter_critical(
    OresNativeActorScheduler* scheduler);
int ores_native_actor_scheduler_arm_critical(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
int ores_native_actor_scheduler_claim_critical(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
int ores_native_actor_scheduler_leave_critical(OresNativeActorScheduler* scheduler);
/* One same-domain scalar child result per scheduler. Bind before dispatch.
 * Only the child may complete and the bound parent may reserve one self-WAKE.
 * A successful result is published after physical child retirement. STOP
 * of the parent revokes a pending ticket. STOP of the child without a
 * result wakes the live parent with failure. No data channel is allocated. */
int ores_native_actor_scheduler_bind_scalar_join(OresNativeActorScheduler* scheduler,
    OresNativeActorRef parent, OresNativeActorRef child);
/* Trusted source bootstrap only. The channel has exactly these two guest
 * endpoints, no external producer/close, and direct waits cannot run another
 * turn on the same activation until the wait resolves. */
int ores_native_actor_scheduler_bind_closed_scalar_join(OresNativeActorScheduler* scheduler,
    OresNativeActorRef parent, OresNativeActorRef child, uint32_t channel);
typedef enum {
    ORES_NATIVE_SCALAR_JOIN_DENIED = 0,
    ORES_NATIVE_SCALAR_JOIN_READY,
    ORES_NATIVE_SCALAR_JOIN_PENDING
} OresNativeScalarJoinEntry;
OresNativeScalarJoinEntry ores_native_actor_scheduler_try_scalar_join(
    OresNativeActorScheduler* scheduler, int64_t* value);
int ores_native_actor_scheduler_arm_scalar_join(OresNativeActorScheduler* scheduler,
    OresNativeWakeTicket ticket);
typedef enum {
    ORES_NATIVE_JOIN_ARM_DENIED = 0,
    ORES_NATIVE_JOIN_ARMED,
    ORES_NATIVE_JOIN_ARM_DEADLOCK
} OresNativeJoinArmResult;
OresNativeJoinArmResult ores_native_actor_scheduler_arm_scalar_join_checked(
    OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket);
int ores_native_actor_scheduler_complete_scalar_child(OresNativeActorScheduler* scheduler,
    int64_t value);
int ores_native_actor_scheduler_current_scalar_join(OresNativeActorScheduler* scheduler,
    OresNativeWakeTicket ticket, int64_t* value);
uint64_t ores_native_actor_scheduler_timers_fired(OresNativeActorScheduler* scheduler);
size_t ores_native_actor_scheduler_outstanding_wake_loans(
    OresNativeActorScheduler* scheduler, OresNativeActorRef producer);
uint64_t ores_native_actor_scheduler_wakes_completed(
    OresNativeActorScheduler* scheduler);
int ores_native_actor_scheduler_publish_control(
    OresNativeActorScheduler* scheduler, OresNativeActorRef parent, uint64_t payload);
/* Child must be a valid actor in the same scheduler, distinct from parent.
 * Returns 0 on reserved CONTROL saturation, stale refs or parent retirement.
 * Never invokes on_panic directly on the publishing child's carrier.
 */
/* Idempotent, current DATA/WAKE or active guest task only. Does not stop, finalize or notify. */
int ores_native_actor_scheduler_fence_current_panic(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
int ores_native_actor_scheduler_publish_failure(
    OresNativeActorScheduler* scheduler, OresNativeActorRef parent,
    OresNativeActorTerminalFailure failure);
/* Carrier affinity window (CONTINUATION_LOCALITY_V1 rule 5): a carrier prefers
 * a WAKE/TASK/DATA turn whose actor it ran last, within the first `window`
 * entries of the queue. 0 disables it; the maximum is 64. Call before carriers
 * start taking turns. Returns 0 for an invalid window. */
int ores_native_actor_scheduler_set_affinity_window(
        OresNativeActorScheduler* s, uint32_t window);
/* Turns taken ahead of their queue head because of carrier affinity. */
uint64_t ores_native_actor_scheduler_affine_picks(OresNativeActorScheduler* s);
/* Number of turns changing physical carriers since their actor's previous
 * turn; WAKE/TASK-only count isolates resumed continuation migrations.
 * These are cache-locality PROXIES, not hardware L1/L2 miss measurements.
 * Counter reads are lock-protected; NULL returns zero. */
uint64_t ores_native_actor_scheduler_carrier_migrations(OresNativeActorScheduler* s);
uint64_t ores_native_actor_scheduler_continuation_migrations(OresNativeActorScheduler* s);
uint64_t ores_native_actor_scheduler_control_completed(
    OresNativeActorScheduler* scheduler);
OresNativeActorScheduler* ores_native_actor_scheduler_open(
    size_t actor_count, size_t per_actor_capacity, size_t workers,
    OresNativeActorTaskFn callback, void* ctx);
/* Legacy index admission requires an already-spawned host actor.\n * New hosts should use the generation-checked actor ref send API.\n * O(1), nonblocking admission. Returns 1 on accepted, 0 on capacity or retirement.
 * Does not allocate and never invokes callbacks inline. Capacity includes the
 * currently executing task. Caller retains ownership on rejection.
 */
int ores_native_actor_scheduler_submit(
    OresNativeActorScheduler* scheduler, size_t actor_index, uint64_t payload);
/* No new tasks after retirement, but previously accepted tasks drain. */
void ores_native_actor_scheduler_retire(OresNativeActorScheduler* scheduler);
/* Wait for every accepted callback to complete; may not be called from its worker. */
int ores_native_actor_scheduler_drain(OresNativeActorScheduler* scheduler);
/* Whether this OS thread is currently executing a callback from scheduler.
 * Only intended for immediate deadlock prevention in VM teardown. */
/* True inside a native actor scheduler callback on ANY scheduler. This is
 * a physical-carrier guard, not an actor-identity permission check. */
int ores_native_actor_scheduler_is_any_current_carrier(void);
int ores_native_actor_scheduler_is_current_carrier(OresNativeActorScheduler* scheduler);
/*
 * Trusted-host bounded, nonallocating commit. Both exact actor generations
 * must be READY/RUNNING/SUSPENDED and not stopping or retired, serialized
 * under the SAME scheduler lifecycle mutex used by STOP/retirement.
 * The callback MUST NOT allocate, suspend, lock other mutexes, call a
 * scheduler API, run guest code or destructors, or block the carrier.
 * This is NOT a guest ABI, transport for functions, or a generic executor.
 */
typedef int (*OresNativeActorBoundedCommitV1)(void* opaque);
int ores_native_actor_scheduler_commit_if_both_live_v1(
    OresNativeActorScheduler* scheduler, OresNativeActorRef sender,
    OresNativeActorRef recipient, OresNativeActorBoundedCommitV1 commit,
    void* opaque);
/* Trusted host-only guard: true during ANY native actor scheduler callback,
 * regardless of which scheduler owns the carrier. This does not grant actor
 * authority; callers use it to reject unsafe fallback to foreign/root pools.
 * Returns zero on external producer threads and between actor turns. */
int ores_native_actor_scheduler_in_any_actor_turn(void);
/* Exact live actor identity for trusted callback/FFI bridges only. */
int ores_native_actor_scheduler_is_current_actor(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor);
/* Original DATA-mail admission sequence for the current authenticated
 * physical actor carrier only. Returns 0 (without modifying *out_sequence)
 * on any non-DATA, STOP, foreign actor/thread or nonexecuting context.
 * The sequence is minted and stored alongside the DATA mailbox payload at
 * successful admission; WAKE/SourceTask resume requires a separate issuance
 * path and is intentionally unbound here. This is a trusted-host API, not
 * a guest-callable source of HTTP request authority. */
int ores_native_actor_scheduler_current_data_mail_sequence(
    OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
    uint64_t* out_sequence);
/* Logical execution identity for the current guest turn. The execution id is
 * not a heap id and is not a carrier/thread id. For actor turns the allocation
 * domain names the actor-owned domain independently. Returns zero outside an
 * authenticated current turn. */
int ores_native_actor_scheduler_current_execution_context(
    OresNativeActorScheduler* scheduler, OresNativeExecutionContext* out);
/* Host CONTROL-plane wake only: signals an existing scheduler condition.
 * Does not admit actor mail, start workers, invoke guest code, or count as
 * a supervisor delivery receipt. Returns zero once retired.
 * Caller must fence the scheduler's lifetime. */
int ores_native_actor_scheduler_signal_control(OresNativeActorScheduler* scheduler);
/* Requires retirement, drained tasks AND caller-owned submitter fence.
 * Returns 0 when not ready; after success the pointer is invalid.
 */
int ores_native_actor_scheduler_try_destroy(OresNativeActorScheduler* scheduler);
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
/* Every later turn of this scheduler is chosen by AttoScheduleControlV1. It
 * must have one carrier. */
void ores_native_actor_scheduler_control_schedule(OresNativeActorScheduler* scheduler);
/* Calls EXPIRE once, outside all locks, when the virtual clock reaches DEADLINE.
 * It is a limit for work that hangs: the clock only gets there when no lane has
 * work, because work that is ready does not take seconds. */
void ores_native_actor_scheduler_control_limit(OresNativeActorScheduler* scheduler,
    uint64_t deadline_ns, void (*expire)(void*), void* context);
#endif
/* Actor-ready selection, distinct from POSIX carrier scheduling. AUTO uses
 * bounded locality and ROUND_ROBIN takes the oldest ready lane per class.
 * WORK_STEALING gives a lane a stable home within this scheduler and lets
 * peers take its ready work. CONTROL and cleanup stay on shared FIFO queues.
 * Bootstrap-only. Unsupported modes are rejected. */
typedef enum {
    ORES_NATIVE_QUEUE_AUTO = 0,
    ORES_NATIVE_QUEUE_ROUND_ROBIN = 2,
    ORES_NATIVE_QUEUE_WORK_STEALING = 3
} OresNativeQueuePolicy;
int ores_native_actor_scheduler_configure_queue_policy(
    OresNativeActorScheduler* scheduler, OresNativeQueuePolicy policy);
int ores_native_actor_scheduler_queue_policy(
    OresNativeActorScheduler* scheduler, OresNativeQueuePolicy* out);
/* Physical turns claimed from a peer home in work-stealing mode. */
uint64_t ores_native_actor_scheduler_stolen_turns(OresNativeActorScheduler* scheduler);
/* Configure all subsequently created carriers for explicit POSIX SCHED_FIFO.
 * Bootstrap-only: must precede carrier creation and message/control admission.
 * Configuration success does not imply the process has permission to create
 * such threads; prestart fails closed if pthread_create rejects the policy. */
int ores_native_actor_scheduler_configure_fifo(
    OresNativeActorScheduler* scheduler, int priority);
/* Bounded idle spin: before parking in the kernel, an idle carrier busy-polls
 * for new work for at most spin_ns (0 disables; max 1,000,000). A handoff that
 * arrives inside the budget costs a cache-line transfer instead of a futex
 * sleep + wake, at the price of burning that CPU while idle. Bootstrap-only,
 * same rule as configure_fifo. Spinning never delays CONTROL or retirement:
 * both bump the same work epoch the spinner polls. */
int ores_native_actor_scheduler_configure_idle_spin(
    OresNativeActorScheduler* scheduler, uint32_t spin_ns);
/* Pin carrier k to cpus[k % count] (one CPU per carrier) from thread creation.
 * Linux only; returns 0 on other OSes, for CPUs outside the process's current
 * affinity mask, or after bootstrap. Configuration is not evidence: use
 * cpu_affinity_observed after prestart_carriers. */
int ores_native_actor_scheduler_configure_cpu_affinity(
    OresNativeActorScheduler* scheduler, const uint32_t* cpus, size_t count);
/* True only when affinity was configured, every carrier has started, and each
 * carrier read back an OS affinity of exactly its one configured CPU and was
 * running on it. Required by hard-RT admission; not sufficient for it (IRQ
 * routing, nohz_full, cpuset partitions and memory residency are separate). */
int ores_native_actor_scheduler_cpu_affinity_observed(
    OresNativeActorScheduler* scheduler);
/* True only after every configured SCHED_FIFO carrier has been created. */
int ores_native_actor_scheduler_fifo_carriers_ready(
    OresNativeActorScheduler* scheduler);
/* Move every pthread_create out of the future admission path. This is a
 * necessary but deliberately insufficient hard-RT primitive: it does not
 * qualify scheduler policy, priority inheritance, CPU/IRQ isolation, memory
 * residency, or WCET. Must run before any message/control admission. */
int ores_native_actor_scheduler_prestart_carriers(
    OresNativeActorScheduler* scheduler);
/* Compatibility spelling for RT VM bootstrap; delegates to the stronger
 * current prestart-carriers invariant rather than maintaining another state. */
int ores_native_actor_scheduler_prestart_realtime(
    OresNativeActorScheduler* scheduler);
int ores_native_actor_scheduler_all_carriers_started(
    OresNativeActorScheduler* scheduler);
/* True only when the scheduler mutex was successfully initialized with the
 * POSIX priority-inheritance protocol. Hard-RT admission should require this
 * (or a separately qualified synchronization protocol). */
int ores_native_actor_scheduler_priority_inheritance_enabled(
    OresNativeActorScheduler* scheduler);
/* Pthreads created on demand unless explicitly prestarted; includes those
 * workers until retirement. Caller-driven schedulers report zero. */
size_t ores_native_actor_scheduler_started_carriers(OresNativeActorScheduler* scheduler);
/* Opt-in carrier observations, enabled before work admission. Thread identities
 * are non-recycling process-local thread-lifetime IDs. Physical turns include
 * cleanup and retained DATA dispatch. */
typedef struct {
    uint64_t thread_identity;
    uint64_t os_thread_id; /* zero when platform does not expose it */
    uint64_t turns, data_turns, wake_turns, control_turns;
    uint64_t io_polls, io_parks, timer_polls;
} OresNativeCarrierObservation;
int ores_native_actor_scheduler_enable_carrier_observation(OresNativeActorScheduler* scheduler);
int ores_native_actor_scheduler_observe_carriers(OresNativeActorScheduler* scheduler,
    OresNativeCarrierObservation* observations, size_t count, size_t* peak_running);
uint64_t ores_native_actor_scheduler_accepted(OresNativeActorScheduler* scheduler);
uint64_t ores_native_actor_scheduler_rejected(OresNativeActorScheduler* scheduler);
uint64_t ores_native_actor_scheduler_completed(OresNativeActorScheduler* scheduler);
/* Accepted DATA settled by abandonment rather than processing. Includes
 * fenced queued mail and abandoned retained invocations across generations. */
uint64_t ores_native_actor_scheduler_abandoned_data(OresNativeActorScheduler* scheduler);
#ifdef ORESLANG_NATIVE_TEST_PTHREAD_CREATE_FAILURE
/* Test-only deterministic worker-create failure; no production symbol. */
void ores_native_actor_scheduler_test_fail_next_create(void);
#endif
#ifdef ORESLANG_NATIVE_TEST_EXECUTION_EXHAUSTION
/* Test-only execution-id exhaustion control; no production symbol. */
int ores_native_actor_scheduler_test_set_next_execution(
    OresNativeActorScheduler* scheduler, uint64_t next_execution);
#endif
#ifdef __cplusplus
}
#endif
