#include "oreslang/runtime/SourceActorBootstrap.h"
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include "oreslang/runtime/NativeOresVM.h"
#include "oreslang/runtime/NativeAwaitTraceBridge.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/socket.h>
#define ORES_SOURCE_HOST_SOCKET 1
#endif
#include <time.h>

#define SOURCE_ACTOR_MAGIC UINT64_C(0x4f52455353504157)
#define SOURCE_GROUP_SLOTS 64u
#define SOURCE_GROUP_ROOT_SLOT (SOURCE_GROUP_SLOTS - 1u)
#define SOURCE_GROUP_CARRIERS 4u
#define SOURCE_GROUP_MAILBOX 128u
#define SOURCE_TRACE_EXECUTIONS 128u
#define SOURCE_TRACE_CONTINUATIONS 128u
#define SOURCE_ROOT_CONTROL_SUSPEND UINT64_C(1)
#define SOURCE_ROOT_CONTROL_RESUME UINT64_C(2)
#define SOURCE_ROOT_CONTROL_DONE_SUSPEND UINT64_C(3)
#define SOURCE_ROOT_CONTROL_DONE_RESUME UINT64_C(4)
/* Initial generation; root trace callbacks remain resident in v1. */
#define SOURCE_ACTOR_BOOTSTRAP_CODE_GENERATION UINT64_C(1)

typedef struct {
    OresLogicalFrameV1 frame;
    OresLogicalFrameObligationV1 continuation_pin;
    OresNativeWakeTicket wake;
    OresNativeWakeTicket timer;
    OresNativeRetainedDataTicket data;
    size_t next_step;
    /* Immutable callback identity for the retained DATA turn. Its image
     * remains owned by actor->code_lease until this turn is fully settled. */
    AttoActorTaskRouteV1 route;
    uint64_t code_generation;
} SourceActorAwait;

#include "oreslang/runtime/SourceActorProtocol.h"

typedef struct {
    int fd;
    uint64_t timeout_ns;
} SourceActorHostRead;

typedef struct {
    uint64_t magic;
    uint64_t id;
    OresActorI64Heap* heap;
    OresNativeActorLogicalFramesV1* logical_frames;
    // Set before READY, accessed only by this incarnation's serial turns.
    uint32_t frame_budget, lifetime_frames_left;
    int frame_policy_set, lifetime_limited;
    atomic_int logical_frame_failed;
    OresNativeActorRef ref;
    OresSourceActorInit constructor;
    /* Written only under group.mutex (spawn, or code adoption on the actor's
     * own lane); the actor lane is the only caller. */
    OresSourceActorMessage on_message;
    /* Heap slot capacity (fields + handler-owned temporaries). Changes only
     * through a schema-migrating route adopted on the actor's own lane. */
    uint64_t fields;
    /* Hot code route v1 (same incarnation, same actor-owned heap).
     * code_lease: lease on the image currently executing, NULL for the image
     * statically linked into the host. published_generation and pending_* are
     * guarded by group.mutex. A pending route is adopted only at the start of
     * this actor's next DATA turn, so no turn ever runs two images and the old
     * image's lease is dropped only by the actor itself, after it left it. */
    AttoActorCodeLeaseV1* code_lease;
    uint64_t published_generation;
    OresSourceActorMessage pending_on_message;
    AttoActorTaskRouteV1 pending_task_route;
    AttoActorCodeLeaseV1* pending_lease;
    uint64_t pending_generation;
    /* Schema-migrating route (NULL pending_migrate: code-only). The plan
     * context and mutability table are owned by the image behind
     * pending_lease, so they stay valid until that lease is released. */
    AttoActorStateMigrateV1 pending_migrate;
    void* pending_migrate_context;
    const unsigned char* pending_new_mutable;
    uint64_t pending_new_fields;
    uint64_t pending_new_slots;
    uint64_t pending_budget;           /* staged-byte budget, UINT64_MAX = unlimited */
    uint64_t pending_old_fields;       /* old field count for evidence, 0 = unknown */
    /* Slot capacity the latest PUBLISHED route expects (guarded by group.mutex). */
    uint64_t published_slots;
    atomic_int route_pending;
    atomic_uint_fast64_t adopted_generation;
    /* Turn counters when the current image was adopted: later turns, and only
     * those, were run by it. Written on the actor lane before
     * adopted_generation is published. */
    atomic_uint_fast64_t adopted_successful;
    atomic_uint_fast64_t adopted_failed;
    /* Heap status of the last failed migrating adoption (0 = none). */
    atomic_int route_failure;
    int failure_settled;             /* group.mutex: the publisher knows the old schema is live */
    /* Old-heap field values around the last migrating adoption (evidence for
     * atto-cbc21 HU07/HU14): `before` is what the migrator was given,
     * `after` is re-read from the old heap after a refusal. Owned here,
     * written only on the actor lane, read under group.mutex. */
    int64_t* evidence_before;
    int64_t* evidence_after;
    uint64_t evidence_count;
    int evidence_after_valid;
    OresSourceActorTaskBody task_body;
    OresSourceActorTaskResume task_resume;
    const OresSourceActorTaskStep* task_steps;
    size_t task_step_count;
    SourceActorHostRead host_read;
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    atomic_uint_fast64_t test_timer_arms;
    atomic_uint_fast64_t test_io_arms;
#endif
    /* Accessed only under this actor's authenticated physical lease. */
    SourceActorAwait awaiting;
    SourceProtocol* protocol;
    atomic_int initialized;
    atomic_int startup_state;
    atomic_int constructor_started;
    atomic_int stop_requested;
    atomic_int join_started;
    /* Protected by group.mutex; retirement drains these admitted observers. */
    unsigned blocking_ready_waiters;
    atomic_uint_fast64_t processed;
    atomic_uint_fast64_t successful;
    atomic_uint_fast64_t failed;
    atomic_uint_fast64_t failure_code;
    atomic_int_fast64_t last_result;
} SourceActor;

typedef struct {
    pthread_cond_t completed;
    OresNativeActorFuture* ready_future;
    OresSourceActorContinuation continuation;
    OresSourceActorIdContinuation id_continuation;
    SourceActor* actor;
    OresSourceActorId actor_id;
    OresNativeSuspensionLink link;
    uint64_t source_token;
    int suspend_recorded;
    int done;
    int outcome;
    int64_t result;
} ReadyAwaitFrame;

typedef struct {
    pthread_cond_t completed;
    OresNativeActorFuture* done_future;
    OresSourceActorContinuation continuation;
    OresSourceActorIdContinuation id_continuation;
    SourceActor* actor;
    OresSourceActorId actor_id;
    OresNativeSuspensionLink link;
    uint64_t source_token;
    int suspend_recorded;
    int done;
    int64_t result;
} DoneAwaitFrame;

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t observer_drained;
    pthread_cond_t startup_changed;
    pthread_cond_t protocol_receipt_ready;
    OresNativeVM* vm;
    int io_enabled;
    OresNativeActorRef root_ref;
    OresNativeExecutionContextStore* executions;
    OresNativeContinuationStore* continuations;
    ReadyAwaitFrame* pending_ready;
    DoneAwaitFrame* pending_done;
    SourceActor* actors[SOURCE_GROUP_SLOTS];
    size_t next_slot;
    size_t live;
    size_t peak;
    atomic_uint_fast64_t terminal_notices;
    atomic_uint_fast64_t terminal_panic_notices;
    atomic_uint_fast64_t terminal_stopped_notices;
    atomic_uint_fast64_t last_panic_code;
} SourceActorGroup;

/* Process-local trusted-main group; the compiler only supports linear refs
 * in a zero-argument top-level main. There is exactly one worker pool per
 * active group, not one pool per actor.
 */
static SourceActorGroup group = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .observer_drained = PTHREAD_COND_INITIALIZER,
    .startup_changed = PTHREAD_COND_INITIALIZER,
    .protocol_receipt_ready = PTHREAD_COND_INITIALIZER
};
/* Protected by group.mutex. Never wraps or resets across VM group reopen. */
static uint64_t next_actor_id = UINT64_C(4100);
static _Thread_local OresNativeExecutionHandle current_source_execution;

/* Defined below; the test hooks in the next block call them first. C99 and
 * later reject implicit declarations (an error in clang 16+). */
static void ensure(int condition);
static void group_lock(void);
static void group_unlock(void);

/* Trusted compiler-generated, *synchronous* native actor-frame ABI.
 * The physical worker token is never sent to the guest. Carrier and actor
 * identity are checked by NativeActorLogicalFramesV1 on every operation.
 * This first scalar source profile does not suspend or migrate in a handler.
 */
static _Thread_local SourceActor* frame_actor;
static _Thread_local OresNativeActorLogicalFramesV1* frame_store;
static _Thread_local OresLogicalTurnV1 frame_turn;
static _Thread_local OresLogicalFrameV1 frame_handle;
static _Thread_local int frame_active;
static _Thread_local int frame_faulted;
/* First failure of the current turn; later ones are consequences of it. */
static _Thread_local uint64_t frame_failure_code;
static _Thread_local int64_t frame_string_handle;
static _Thread_local int frame_string_loaded;

static void fail_compiled_turn(uint64_t code) {
    if (!frame_faulted) {
        frame_failure_code = code;
        if (frame_actor)
            ensure(ores_native_vm_fence_current_panic(
                group.vm, ORES_NATIVE_VM_MAIN, frame_actor->ref));
    }
    frame_faulted = 1;
    if (frame_actor) {
        atomic_store_explicit(&frame_actor->logical_frame_failed, 1, memory_order_release);
        atomic_store_explicit(&frame_actor->failure_code,
                              frame_failure_code, memory_order_release);
    }
}

static int reject_compiled_frame(void) {
    fail_compiled_turn(ORES_SOURCE_ACTOR_FAILURE_FRAME);
    return 0;
}

/* Separate from frame_actor: these callbacks have no scalar frame API.
 * A returning guest must unwind its own temporaries before reporting panic. */
typedef struct {
    SourceActor* owner;
    int initializing;
    int panicked;
} SourceCallback;
static _Thread_local SourceCallback* current_callback;

static void enter_callback(SourceCallback* scope, SourceActor* owner, int initializing) {
    ensure(!current_callback && !frame_actor);
    *scope = (SourceCallback){owner, initializing, 0};
    current_callback = scope;
}

void oreslang_source_actor_panic(void) {
    if (frame_actor) {
        fail_compiled_turn(ORES_SOURCE_ACTOR_FAILURE_PANIC);
        return;
    }
    SourceCallback* scope = current_callback;
    if (!scope) abort(); /* no actor turn owns this failure */
    if (scope->panicked) return;
    scope->panicked = 1;
    SourceActor* actor = scope->owner;
    if (!scope->initializing) {
        ensure(ores_native_vm_fence_current_panic(group.vm, ORES_NATIVE_VM_MAIN, actor->ref));
        return;
    }
    /* Constructor CONTROL uses the startup/STOP lock. Never grant arbitrary
     * CONTROL handlers the authority to impersonate a guest DATA turn. */
    group_lock();
    atomic_store_explicit(&actor->logical_frame_failed, 1, memory_order_release);
    atomic_store_explicit(&actor->failure_code, ORES_SOURCE_ACTOR_FAILURE_PANIC,
                          memory_order_release);
    if (!atomic_load_explicit(&actor->stop_requested, memory_order_acquire)) {
        ensure(ores_native_vm_stop_sealed(group.vm, ORES_NATIVE_VM_MAIN, actor->ref));
        atomic_store_explicit(&actor->stop_requested, 1, memory_order_release);
    }
    group_unlock();
}

/* One compiled scalar receiver frame (64-byte preallocated slot) per turn.
 * These are not a guest FFI: they are emitted only by LLVM AOT actor handlers.
 * Ref32/ActorRef never carry the private frame store or physical turn token.
 */
void oreslang_source_actor_frame_configure(uint32_t depth, uint32_t lifetime) {
    // Only a generated constructor can install a stricter policy. A code
    // replacement must never replenish an existing incarnation's credit.
    SourceCallback* scope = current_callback;
    if (!scope || !scope->initializing || scope->panicked ||
        scope->owner->frame_policy_set || depth > 16 || lifetime > 64) {
        oreslang_source_actor_panic();
        return;
    }
    SourceActor* actor = scope->owner;
    actor->frame_policy_set = 1;
    actor->frame_budget = depth;
    actor->lifetime_limited = lifetime != 0;
    actor->lifetime_frames_left = lifetime;
}

/* DATA owns the serial actor lane. Charge only a successful push, before
 * publishing a pin or wake ticket. TASK and WAKE reuse the parked frame. */
static int push_receiver_frame(SourceActor* actor, OresLogicalTurnV1 turn,
                               OresLogicalFrameV1* out) {
    if (!actor->frame_budget ||
        (actor->lifetime_limited && !actor->lifetime_frames_left))
        return 0;
    if (!ores_logical_frames_v1_push(actor->logical_frames, turn, out)) return 0;
    if (actor->lifetime_limited) --actor->lifetime_frames_left;
    return 1;
}

int oreslang_source_actor_frame_push(void) {
    if (!frame_store || frame_faulted || frame_active) return reject_compiled_frame();
    const int admitted = frame_actor
        ? push_receiver_frame(frame_actor, frame_turn, &frame_handle)
        : ores_logical_frames_v1_push(frame_store, frame_turn, &frame_handle);
    if (!admitted)
        return reject_compiled_frame();
    frame_active = 1;
    return 1;
}
static int store_frame_payload(int64_t value) {
    if (!frame_store || !frame_active || frame_faulted ||
        !ores_logical_frames_v1_write(frame_store, frame_handle, 0, &value, sizeof(value)))
        return reject_compiled_frame();
    return 1;
}
static int load_frame_payload(int64_t* out) {
    if (!frame_store || !frame_active || frame_faulted || !out ||
        !ores_logical_frames_v1_read(frame_store, frame_handle, 0, out, sizeof(*out)))
        return reject_compiled_frame();
    return 1;
}
int oreslang_source_actor_frame_store_i64(int64_t value) {
    if (frame_string_handle) return reject_compiled_frame();
    return store_frame_payload(value);
}
int oreslang_source_actor_frame_load_i64(int64_t* out) {
    if (frame_string_handle) return reject_compiled_frame();
    return load_frame_payload(out);
}
int oreslang_source_actor_frame_store_string(int64_t value) {
    if (!frame_string_handle || value != frame_string_handle) return reject_compiled_frame();
    return store_frame_payload(value);
}
int oreslang_source_actor_frame_load_string(int64_t* out) {
    int64_t handle = 0;
    if (!frame_string_handle || !out || !load_frame_payload(&handle) ||
        handle != frame_string_handle) return reject_compiled_frame();
    frame_string_loaded = 1;
    *out = handle;
    return 1;
}
int oreslang_source_actor_frame_pop(void) {
    if (!frame_store || !frame_active || frame_faulted ||
        !ores_logical_frames_v1_pop(frame_store, frame_handle))
        return reject_compiled_frame();
    frame_active = 0;
    frame_handle = (OresLogicalFrameV1){0};
    return 1;
}

static int invoke_frame(
        SourceActor* instance, OresNativeActorLogicalFramesV1* store,
        uint64_t owner, uint64_t incarnation, OresActorI64Heap* heap,
        OresActorTurn turn, OresSourceActorMessage receive, int64_t payload,
        int is_string, int64_t* out) {
    OresLogicalTurnV1 logical = {0};
    if (frame_store || !store || !heap || !receive || !out ||
        !ores_logical_frames_v1_begin(store, owner, incarnation, &logical)) return 0;
    frame_actor = instance;
    frame_store = store;
    frame_turn = logical;
    frame_handle = (OresLogicalFrameV1){0};
    frame_active = 0;
    frame_faulted = 0;
    frame_failure_code = 0;
    frame_string_handle = is_string ? payload : 0;
    frame_string_loaded = 0;

    int64_t result = receive(heap, turn.domain, turn.epoch, payload);
    int succeeded = !frame_faulted && !frame_active && (!is_string || frame_string_loaded) &&
                    ores_logical_frames_v1_end(store, logical);
    if (succeeded) {
        *out = result;
    } else {
        /* Cancel scrubs a dirty frame when a callback fails or misses pop. */
        (void)ores_logical_frames_v1_cancel(store, logical);
    }
    frame_actor = NULL;
    frame_store = NULL;
    frame_turn = (OresLogicalTurnV1){0};
    frame_handle = (OresLogicalFrameV1){0};
    frame_active = 0;
    frame_faulted = 0;
    frame_string_handle = 0;
    frame_string_loaded = 0;
    return succeeded;
}

static int invoke_scalar_frame(
        SourceActor* instance, OresNativeActorLogicalFramesV1* store,
        uint64_t owner, uint64_t incarnation, OresActorI64Heap* heap,
        OresActorTurn turn, OresSourceActorMessage receive, int64_t payload, int64_t* out) {
    return invoke_frame(instance, store, owner, incarnation, heap, turn, receive, payload, 0, out);
}

int oreslang_source_actor_frame_invoke_scalar(
        OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
        OresNativeActorLogicalFramesV1* frames, OresActorI64Heap* heap,
        OresActorTurn turn, OresSourceActorMessage receive, int64_t payload, int64_t* out) {
    uint64_t mail_sequence = 0;
    if (!ores_native_actor_scheduler_current_data_mail_sequence(scheduler, actor, &mail_sequence)) return 0;
    return invoke_scalar_frame(NULL, frames, actor.actor_slot + 1, actor.generation,
                               heap, turn, receive, payload, out);
}

int oreslang_source_actor_frame_invoke_string_handle(
        OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
        OresNativeActorLogicalFramesV1* frames, OresActorI64Heap* heap,
        OresActorTurn turn, OresSourceActorMessage receive, int64_t handle, int64_t* out) {
    uint64_t mail_sequence = 0;
    if (handle <= 0 ||
        !ores_native_actor_scheduler_current_data_mail_sequence(scheduler, actor, &mail_sequence) ||
        !ores_actor_i64_heap_matches_turn(heap, turn, actor.actor_slot + 1, actor.generation)) return 0;
    return invoke_frame(NULL, frames, actor.actor_slot + 1, actor.generation, heap,
                        turn, receive, handle, 1, out);
}

int oreslang_source_actor_frame_invoke_http_resume(
        OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
        OresNativeWakeTicket wake, OresNativeRetainedDataTicket retained,
        OresNativeActorLogicalFramesV1* frames, OresActorI64Heap* heap,
        OresActorTurn turn, OresSourceActorMessage resume, int64_t pc, int64_t* out) {
    if (pc <= 0 || retained.actor.scheduler_domain != actor.scheduler_domain
            || retained.actor.actor_slot != actor.actor_slot
            || retained.actor.generation != actor.generation
            || !ores_native_actor_scheduler_is_current_wake(scheduler, wake)
            || !ores_native_actor_scheduler_is_current_retained_data(scheduler, retained)
            || !ores_actor_i64_heap_matches_turn(heap, turn, actor.actor_slot + 1, actor.generation))
        return 0;
    return invoke_frame(NULL, frames, actor.actor_slot + 1, actor.generation,
                        heap, turn, resume, pc, 0, out);
}

#ifdef ORESLANG_SOURCE_ACTOR_TESTING
static atomic_int test_hold_initialization;
static atomic_int test_initialization_entered;
static atomic_int test_hold_readiness_publication;
static atomic_int test_readiness_publication_entered;
/* Deterministic pointer-address reuse is test-only. Normal source execution
 * physically frees every SourceActor allocation after verified DONE. */
static int test_force_address_reuse;
static SourceActor* test_recycled_actor;
static uint64_t test_address_reuses;

void oreslang_source_actor_test_hold_initialization(int hold) {
    if (hold) {
        atomic_store_explicit(
            &test_initialization_entered, 0, memory_order_release);
        atomic_store_explicit(
            &test_hold_initialization, 1, memory_order_release);
    } else {
        atomic_store_explicit(
            &test_hold_initialization, 0, memory_order_release);
    }
}

int oreslang_source_actor_test_initialization_entered(void) {
    return atomic_load_explicit(
        &test_initialization_entered, memory_order_acquire);
}

void oreslang_source_actor_test_hold_readiness_publication(int hold) {
    if (hold) {
        atomic_store_explicit(
            &test_readiness_publication_entered, 0, memory_order_release);
        atomic_store_explicit(
            &test_hold_readiness_publication, 1, memory_order_release);
    } else {
        atomic_store_explicit(
            &test_hold_readiness_publication, 0, memory_order_release);
    }
}

int oreslang_source_actor_test_readiness_publication_entered(void) {
    return atomic_load_explicit(
        &test_readiness_publication_entered, memory_order_acquire);
}
uint64_t oreslang_source_actor_test_terminal_notices(void) {
    return atomic_load_explicit(&group.terminal_notices, memory_order_acquire);
}
uint64_t oreslang_source_actor_test_panic_notices(void) {
    return atomic_load_explicit(&group.terminal_panic_notices, memory_order_acquire);
}
uint64_t oreslang_source_actor_test_stopped_notices(void) {
    return atomic_load_explicit(&group.terminal_stopped_notices, memory_order_acquire);
}
uint64_t oreslang_source_actor_test_last_panic_code(void) {
    return atomic_load_explicit(&group.last_panic_code, memory_order_acquire);
}

void oreslang_source_actor_test_force_address_reuse(int enabled) {
    group_lock();
    test_force_address_reuse = !!enabled;
    if (!enabled && test_recycled_actor) {
        free(test_recycled_actor);
        test_recycled_actor = NULL;
    }
    group_unlock();
}

uint64_t oreslang_source_actor_test_address_reuses(void) {
    group_lock();
    const uint64_t count = test_address_reuses;
    group_unlock();
    return count;
}

void oreslang_source_actor_test_advance_next_actor_id(uint64_t candidate) {
    group_lock();
    ensure(!group.vm && group.live == 0 &&
        candidate != 0 && candidate >= next_actor_id);
    next_actor_id = candidate;
    group_unlock();
}
#endif

static void ensure(int condition) { if (!condition) abort(); }
static void group_lock(void) { ensure(pthread_mutex_lock(&group.mutex) == 0); }
static void group_unlock(void) { ensure(pthread_mutex_unlock(&group.mutex) == 0); }

static int same_allocation(
        OresNativeAllocationDomainRef a,
        OresNativeAllocationDomainRef b) {
    return a.kind == b.kind
        && a.domain == b.domain
        && a.owner == b.owner
        && a.generation == b.generation;
}

static SourceActor* lookup(size_t index) {
    ensure(index < SOURCE_GROUP_ROOT_SLOT);
    SourceActor* actor = group.actors[index];
    ensure(actor && actor->magic == SOURCE_ACTOR_MAGIC);
    return actor;
}

/* All checked by-value identity consumers resolve under group.mutex.
 * Never convert an ID into a pointer, or let malloc address reuse confer
 * authority on an expired incarnation. The process-wide counter does not
 * reset when the source VM group closes, so scheduler slot generations and
 * allocator address collisions are irrelevant to this lookup. */
static SourceActor* lookup_actor_id_locked(OresSourceActorId id) {
    if (id == 0 || !group.vm) return NULL;
    for (size_t slot = 0; slot < group.next_slot; ++slot) {
        SourceActor* actor = group.actors[slot];
        if (actor && actor->id == id) {
            ensure(actor->magic == SOURCE_ACTOR_MAGIC
                && actor->ref.actor_slot == slot);
            return actor;
        }
    }
    return NULL;
}


/* Checked await DONE reserves exclusive physical-join authority before
 * suspension. Native pointers remain internal, never guest-visible IDs. */
static SourceActor* live_actor_pointer_locked(void* opaque);
static void claim_actor_join_locked(SourceActor* actor);
static void source_actor_join_claimed(
    SourceActor* instance, OresNativeVM* vm, OresNativeActorRef target);


int oreslang_source_actor_ready_status(void* opaque) {
    /* Compatibility-only: reject a no-longer-registered pointer before
     * dereference. This still cannot distinguish reused malloc addresses. */
    group_lock();
    SourceActor* instance = live_actor_pointer_locked(opaque);
    const int status = instance
        ? atomic_load_explicit(
            &instance->startup_state, memory_order_acquire) : -1;
    group_unlock();
    return status;
}

int oreslang_source_actor_ready_status_id(OresSourceActorId id) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(id);
    const int status = actor
        ? atomic_load_explicit(&actor->startup_state, memory_order_acquire)
        : -1;
    group_unlock();
    return status;
}


/* Trusted outer-host only. Disable pthread cancellation across the pin so a
 * cancelled external thread cannot strand group.mutex or a retirement pin. */
int oreslang_source_actor_wait_ready_blocking_id(OresSourceActorId identity) {
#ifndef __ANDROID__ /* which cannot cancel a thread */
    int old_cancel_state;
    ensure(pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel_state) == 0);
#endif
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    int outcome = -1;
    if (actor && !atomic_load_explicit(&actor->join_started, memory_order_acquire)) {
        OresNativeExecutionContext carrier = {0};
        int on_carrier = 0;
        for (int domain = 0; domain < ORES_NATIVE_VM_DOMAIN_COUNT; ++domain)
            if (ores_native_vm_current_execution_context(
                    group.vm, (enum OresNativeVMDomain)domain, &carrier))
                on_carrier = 1;
        if (!on_carrier && actor->blocking_ready_waiters < 2u) {
            ++actor->blocking_ready_waiters;
            for (;;) {
                outcome = atomic_load_explicit(&actor->startup_state, memory_order_acquire);
                if (outcome == ORES_SOURCE_ACTOR_STARTUP_READY ||
                    outcome == ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY)
                    break;
                ensure(outcome == ORES_SOURCE_ACTOR_STARTUP_PENDING ||
                       outcome == ORES_SOURCE_ACTOR_STARTUP_INITIALIZING);
                ensure(pthread_cond_wait(&group.startup_changed, &group.mutex) == 0);
            }
            --actor->blocking_ready_waiters;
            ensure(pthread_cond_broadcast(&group.observer_drained) == 0);
        }
    }
    group_unlock();
#ifndef __ANDROID__
    ensure(pthread_setcancelstate(old_cancel_state, NULL) == 0);
#endif
    return outcome;
}

#ifdef ORESLANG_SOURCE_ACTOR_TESTING
unsigned oreslang_source_actor_test_blocking_ready_waiters(OresSourceActorId id) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(id);
    unsigned count = actor ? actor->blocking_ready_waiters : 0;
    group_unlock();
    return count;
}
int oreslang_source_actor_test_join_claimed(OresSourceActorId id) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(id);
    int claimed = actor && atomic_load_explicit(&actor->join_started, memory_order_acquire);
    group_unlock();
    return claimed;
}
#endif

int oreslang_source_actor_message_receipt(
        void* opaque, OresSourceActorMessageReceipt* out) {
    SourceActor* instance = (SourceActor*)opaque;
    if (!instance || instance->magic != SOURCE_ACTOR_MAGIC || !out) return 0;
    *out = (OresSourceActorMessageReceipt){
        .processed_callbacks = atomic_load_explicit(&instance->processed, memory_order_acquire),
        .successful_messages = atomic_load_explicit(&instance->successful, memory_order_acquire),
        .failed_messages = atomic_load_explicit(&instance->failed, memory_order_acquire),
        .failure_code = atomic_load_explicit(&instance->failure_code, memory_order_acquire),
        .last_success_result = atomic_load_explicit(&instance->last_result, memory_order_acquire),
        .stop_requested = atomic_load_explicit(&instance->stop_requested, memory_order_acquire)
    };
    return 1;
}

int oreslang_source_actor_message_receipt_id(
        OresSourceActorId identity, OresSourceActorMessageReceipt* out) {
    group_lock();
    const int ok = oreslang_source_actor_message_receipt(lookup_actor_id_locked(identity), out);
    group_unlock();
    return ok;
}

typedef struct {
    OresNativeActorFuture* future;
    int status;
} SourceReadyFutureCommit;

static int commit_source_ready_future(void* raw) {
    SourceReadyFutureCommit* commit = (SourceReadyFutureCommit*)raw;
    return commit
        && commit->future
        && ores_native_actor_future_complete(commit->future, commit->status);
}

static void settle_ready_if_admitted_locked(ReadyAwaitFrame* frame) {
    ensure(frame && frame == group.pending_ready);
    if (!frame->suspend_recorded) return;

    const int startup_state = atomic_load_explicit(
        &frame->actor->startup_state, memory_order_acquire);
    int future_status = ORES_NATIVE_FUTURE_PENDING;
    if (startup_state == ORES_SOURCE_ACTOR_STARTUP_READY)
        future_status = ORES_NATIVE_FUTURE_READY;
    else if (startup_state
            == ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY)
        future_status = ORES_NATIVE_FUTURE_FAILED;
    else
        return;

    ensure(frame->ready_future != NULL);
    if (ores_native_actor_future_status(frame->ready_future)
            == ORES_NATIVE_FUTURE_PENDING) {
        /*
         * Serialize the fallible Future outcome commit and continuation READY
         * publication against cancellation under the continuation-store lock.
         * Both successful readiness and TERMINATED_BEFORE_READY must wake the
         * root CONTROL lane exactly once; only the Future outcome differs.
         */
        SourceReadyFutureCommit commit = {
            .future = frame->ready_future,
            .status = future_status
        };
        ensure(ores_native_continuation_store_commit_ready(
            group.continuations,
            frame->link.continuation,
            commit_source_ready_future,
            &commit));
    }
}

static void root_suspend_turn(void) {
    group_lock();
    ReadyAwaitFrame* frame = group.pending_ready;
    ensure(frame && !frame->done && !frame->suspend_recorded);

    OresNativeExecutionContext physical = {0};
    ensure(ores_native_vm_current_execution_context(
        group.vm, ORES_NATIVE_VM_MAIN, &physical));
    ensure(physical.allocation.kind == ORES_ALLOCATION_DOMAIN_ACTOR);
    ensure(physical.allocation.owner == SOURCE_GROUP_ROOT_SLOT);

    OresNativeExecutionHandle origin = {0, 0};
    ensure(ores_native_execution_context_store_insert(
        group.executions, &physical, &origin));
    OresNativeContinuationHandle no_parent = {0, 0};
    ensure(ores_native_await_trace_suspend(
        group.executions,
        group.continuations,
        origin,
        no_parent,
        ORES_CONTINUATION_BOUNDARY_AWAIT,
        SOURCE_ACTOR_BOOTSTRAP_CODE_GENERATION,
        frame->source_token,
        &frame->link));

    /*
     * The published continuation owns the durable pin. Drop this callback's
     * insertion reference before its native worker stack is torn down.
     */
    ensure(ores_native_execution_context_store_release(
        group.executions, origin));
    frame->suspend_recorded = 1;
    settle_ready_if_admitted_locked(frame);
    group_unlock();
}

static void root_resume_turn(void) {
    ReadyAwaitFrame* frame;
    OresSourceActorContinuation continuation;
    OresSourceActorIdContinuation id_continuation;
    SourceActor* actor;
    OresSourceActorId actor_id;
    OresNativeSuspensionLink link;
    int future_status;

    group_lock();
    frame = group.pending_ready;
    ensure(frame && frame->suspend_recorded && !frame->done);
    ensure(frame->ready_future != NULL);
    future_status = ores_native_actor_future_status(frame->ready_future);
    ensure(future_status == ORES_NATIVE_FUTURE_READY
        || future_status == ORES_NATIVE_FUTURE_FAILED);
    continuation = frame->continuation;
    id_continuation = frame->id_continuation;
    actor = frame->actor;
    actor_id = frame->actor_id;
    ensure((continuation != NULL) != (id_continuation != NULL));
    link = frame->link;
    group_unlock();

    OresNativeExecutionContext physical = {0};
    ensure(ores_native_vm_current_execution_context(
        group.vm, ORES_NATIVE_VM_MAIN, &physical));
    ensure(physical.allocation.kind == ORES_ALLOCATION_DOMAIN_ACTOR);
    ensure(physical.allocation.owner == SOURCE_GROUP_ROOT_SLOT);

    OresNativeExecutionHandle resumed = {0, 0};
    OresNativeExecutionContext logical = {0};
    ensure(ores_native_await_trace_ready_resume_begin_current_code(
        group.executions,
        group.continuations,
        physical.id,
        link,
        SOURCE_ACTOR_BOOTSTRAP_CODE_GENERATION,
        &resumed,
        &logical));

    /*
     * Even failed readiness resumes once on the root CONTROL lane so the
     * persisted logical suspension can be retired without leaking trace state.
     * Guest continuation code runs only for successful readiness.
     */
    ensure(same_allocation(logical.allocation, physical.allocation));
    int64_t result = 0;
    int outcome = ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY;
    if (future_status == ORES_NATIVE_FUTURE_READY) {
        ensure(!ores_native_store_handle_valid(current_source_execution));
        current_source_execution = resumed;
        result = id_continuation
            ? id_continuation(actor_id)
            : continuation(actor);
        current_source_execution = (OresNativeExecutionHandle){0, 0};
        outcome = ORES_SOURCE_ACTOR_STARTUP_READY;
    }

    ensure(ores_native_await_trace_resume_finish(group.continuations, link));
    ensure(ores_native_execution_context_store_release(
        group.executions, resumed));

    group_lock();
    ensure(frame == group.pending_ready && !frame->done);
    frame->outcome = outcome;
    frame->result = result;
    frame->done = 1;
    ensure(pthread_cond_signal(&frame->completed) == 0);
    group_unlock();
}

static void root_done_suspend_turn(void) {
    group_lock();
    DoneAwaitFrame* frame = group.pending_done;
    ensure(frame && !frame->done && !frame->suspend_recorded);

    OresNativeExecutionContext physical = {0};
    ensure(ores_native_vm_current_execution_context(
        group.vm, ORES_NATIVE_VM_MAIN, &physical));
    ensure(physical.allocation.kind == ORES_ALLOCATION_DOMAIN_ACTOR);
    ensure(physical.allocation.owner == SOURCE_GROUP_ROOT_SLOT);

    OresNativeExecutionHandle origin = {0, 0};
    ensure(ores_native_execution_context_store_insert(
        group.executions, &physical, &origin));
    OresNativeContinuationHandle no_parent = {0, 0};
    ensure(ores_native_await_trace_suspend(
        group.executions,
        group.continuations,
        origin,
        no_parent,
        ORES_CONTINUATION_BOUNDARY_AWAIT,
        SOURCE_ACTOR_BOOTSTRAP_CODE_GENERATION,
        frame->source_token,
        &frame->link));
    ensure(ores_native_execution_context_store_release(
        group.executions, origin));

    frame->suspend_recorded = 1;
    ensure(pthread_cond_signal(&frame->completed) == 0);
    group_unlock();
}

static void root_done_resume_turn(void) {
    DoneAwaitFrame* frame;
    OresSourceActorContinuation continuation;
    OresSourceActorIdContinuation id_continuation;
    SourceActor* actor;
    OresSourceActorId actor_id;
    OresNativeSuspensionLink link;

    group_lock();
    frame = group.pending_done;
    ensure(frame && frame->suspend_recorded && !frame->done);
    ensure(frame->done_future != NULL);
    ensure(ores_native_actor_future_status(frame->done_future)
        == ORES_NATIVE_FUTURE_READY);
    continuation = frame->continuation;
    id_continuation = frame->id_continuation;
    actor = frame->actor;
    actor_id = frame->actor_id;
    ensure((continuation != NULL) != (id_continuation != NULL));
    link = frame->link;
    group_unlock();

    OresNativeExecutionContext physical = {0};
    ensure(ores_native_vm_current_execution_context(
        group.vm, ORES_NATIVE_VM_MAIN, &physical));
    ensure(physical.allocation.kind == ORES_ALLOCATION_DOMAIN_ACTOR);
    ensure(physical.allocation.owner == SOURCE_GROUP_ROOT_SLOT);

    OresNativeExecutionHandle resumed = {0, 0};
    OresNativeExecutionContext logical = {0};
    ensure(ores_native_await_trace_resume_begin(
        group.executions,
        group.continuations,
        physical.id,
        link,
        &resumed,
        &logical));
    ensure(same_allocation(logical.allocation, physical.allocation));
    ensure(!ores_native_store_handle_valid(current_source_execution));
    current_source_execution = resumed;
    const int64_t result = id_continuation
        ? id_continuation(actor_id)
        : continuation(actor);
    current_source_execution = (OresNativeExecutionHandle){0, 0};

    ensure(ores_native_await_trace_resume_finish(group.continuations, link));
    ensure(ores_native_execution_context_store_release(
        group.executions, resumed));

    group_lock();
    ensure(frame == group.pending_done && !frame->done);
    frame->result = result;
    frame->done = 1;
    ensure(pthread_cond_signal(&frame->completed) == 0);
    group_unlock();
}

static void initialize(void* raw, size_t slot, uint64_t payload) {
    ensure(raw == &group);
    if (slot == SOURCE_GROUP_ROOT_SLOT) {
        if (payload == SOURCE_ROOT_CONTROL_SUSPEND) root_suspend_turn();
        else if (payload == SOURCE_ROOT_CONTROL_RESUME) root_resume_turn();
        else if (payload == SOURCE_ROOT_CONTROL_DONE_SUSPEND) root_done_suspend_turn();
        else if (payload == SOURCE_ROOT_CONTROL_DONE_RESUME) root_done_resume_turn();
        else abort();
        return;
    }

    ensure(payload == 0);
    SourceActor* instance = lookup(slot);

#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (atomic_load_explicit(
            &test_hold_initialization, memory_order_acquire)) {
        atomic_store_explicit(
            &test_initialization_entered, 1, memory_order_release);
        while (atomic_load_explicit(
                &test_hold_initialization, memory_order_acquire))
            sched_yield();
    }
#endif

    /*
     * Match Java ActorRef.stop(): startup admission and stop admission
     * linearize under the same group mutex. The reserved initialization
     * CONTROL turn survives mailbox sealing, but stop-before-start skips guest
     * construction completely.
     */
    group_lock();
    if (atomic_load_explicit(
            &instance->stop_requested, memory_order_acquire)) {
        atomic_store_explicit(
            &instance->startup_state,
            ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY,
            memory_order_release);
        ensure(pthread_cond_broadcast(&group.startup_changed) == 0);
        ReadyAwaitFrame* frame = group.pending_ready;
        if (frame && frame->actor == instance)
            settle_ready_if_admitted_locked(frame);
        group_unlock();
        return;
    }

    int expected = ORES_SOURCE_ACTOR_STARTUP_PENDING;
    ensure(atomic_compare_exchange_strong_explicit(
        &instance->startup_state,
        &expected,
        ORES_SOURCE_ACTOR_STARTUP_INITIALIZING,
        memory_order_acq_rel,
        memory_order_acquire));
    atomic_store_explicit(
        &instance->constructor_started, 1, memory_order_release);
    group_unlock();

    OresActorTurn turn =
        ores_actor_i64_heap_enter(instance->heap, instance->id, 1);
    SourceCallback scope;
    enter_callback(&scope, instance, 1);
    instance->constructor(instance->heap, turn.domain, turn.epoch);
    current_callback = NULL;
    ores_actor_i64_heap_leave(instance->heap, turn);

#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (atomic_load_explicit(
            &test_hold_readiness_publication, memory_order_acquire)) {
        atomic_store_explicit(
            &test_readiness_publication_entered, 1, memory_order_release);
        while (atomic_load_explicit(
                &test_hold_readiness_publication, memory_order_acquire))
            sched_yield();
    }
#endif

    /*
     * Stop may race an already-running constructor. Re-enter the same group
     * mutex before publishing readiness: if stop acquired it first, readiness
     * fails; if this turn publishes READY first, a later stop cannot retroactively
     * change the already-settled readiness observer.
     */
    group_lock();
    if (atomic_load_explicit(
            &instance->stop_requested, memory_order_acquire)) {
        atomic_store_explicit(
            &instance->startup_state,
            ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY,
            memory_order_release);
    } else {
        atomic_store_explicit(
            &instance->initialized, 1, memory_order_release);
        atomic_store_explicit(
            &instance->startup_state,
            ORES_SOURCE_ACTOR_STARTUP_READY,
            memory_order_release);
    }

    ensure(pthread_cond_broadcast(&group.startup_changed) == 0);
    ReadyAwaitFrame* frame = group.pending_ready;
    if (frame && frame->actor == instance)
        settle_ready_if_admitted_locked(frame);
    group_unlock();
}

static void finish_message(SourceActor* actor, int64_t result, uint64_t failure) {
    if (failure) {
        /* Also covers missing-frame and asynchronous resume failures. */
        ensure(ores_native_vm_fence_current_panic(
            group.vm, ORES_NATIVE_VM_MAIN, actor->ref));
        atomic_store_explicit(&actor->failure_code, failure, memory_order_release);
        atomic_fetch_add_explicit(&actor->failed, 1, memory_order_release);
    } else {
        atomic_store_explicit(&actor->last_result, result, memory_order_relaxed);
        atomic_fetch_add_explicit(&actor->successful, 1, memory_order_release);
    }
    atomic_fetch_add_explicit(&actor->processed, 1, memory_order_release);
    if (failure) {
        group_lock();
        int expected = 0;
        if (atomic_compare_exchange_strong_explicit(
                &actor->stop_requested, &expected, 1,
                memory_order_acq_rel, memory_order_acquire)) {
            ensure(ores_native_vm_stop_sealed(
                group.vm, ORES_NATIVE_VM_MAIN, actor->ref));
        }
        group_unlock();
    }
}

static void suspend_for_child(SourceActor* actor) {
    OresLogicalTurnV1 logical = {0};
    SourceActorAwait pending = {0};
    ensure(!actor->awaiting.data.execution_id);
    pending.route = (AttoActorTaskRouteV1){actor->task_body, actor->task_resume,
        actor->task_steps, actor->task_step_count};
    pending.code_generation = atomic_load_explicit(&actor->adopted_generation, memory_order_acquire);
    ensure((pending.route.body || actor->host_read.fd >= 0) && pending.route.resume && pending.code_generation);
    if (ores_logical_frames_v1_begin(actor->logical_frames, actor->id, 1, &logical)
        && push_receiver_frame(actor, logical, &pending.frame)
        && ores_logical_frames_v1_retain(actor->logical_frames, pending.frame,
            ORES_LOGICAL_FRAME_PIN_V1, &pending.continuation_pin)
        && ores_native_vm_actor_reserve_wake(group.vm, ORES_NATIVE_VM_MAIN,
            actor->ref, actor->ref, 1, logical.generation,
            pending.code_generation, logical.generation, &pending.wake)
        && ores_native_vm_try_schedule_task(group.vm, ORES_NATIVE_VM_MAIN,
            actor->ref, logical.generation) == ORES_NATIVE_TASK_ACCEPTED
        && ores_native_vm_retain_current_data(group.vm, ORES_NATIVE_VM_MAIN, &pending.data)) {
        /* No callback for this actor can run until the DATA lease is released. */
        ensure(ores_logical_frames_v1_park(actor->logical_frames, logical));
        actor->awaiting = pending;
        return;
    }
    if (pending.wake.slot_generation)
        (void)ores_native_vm_actor_cancel_wake(group.vm, ORES_NATIVE_VM_MAIN, pending.wake);
    /* The pin is acquired before any wake/task publication. Failed admission
     * settles it on the original carrier before scrubbing the frame. */
    if (pending.continuation_pin.ticket)
        ensure(ores_logical_frames_v1_release(actor->logical_frames, pending.continuation_pin));
    if (logical.generation) ensure(ores_logical_frames_v1_cancel(actor->logical_frames, logical));
    /* If admission had queued TASK before retain failed, it sees no frame. */
    finish_message(actor, 0, ORES_SOURCE_ACTOR_FAILURE_FRAME);
}
static void claim_child_frame(SourceActor* actor, const SourceActorAwait* pending) {
    ensure(ores_native_vm_is_current_retained_data(group.vm, ORES_NATIVE_VM_MAIN, pending->data));
    ensure(ores_logical_frames_v1_claim_parked(actor->logical_frames, pending->frame.turn));
}

static void publish_child_result(SourceActor* actor, int ok) {
    const OresNativeWakePublishStatus status = ores_native_vm_actor_publish_wake(
        group.vm, ORES_NATIVE_VM_MAIN, actor->awaiting.wake,
        ok ? ORES_NATIVE_WAKE_READY : ORES_NATIVE_WAKE_FAILED);
    ensure(status == ORES_NATIVE_WAKE_PUBLISHED || status == ORES_NATIVE_WAKE_PRODUCER_RETIRED);
}

static void fail_child_task(SourceActor* actor) {
    if (ores_native_vm_actor_transfer_wake(group.vm, ORES_NATIVE_VM_MAIN, actor->awaiting.wake))
        publish_child_result(actor, 0);
}

static int arm_child_timer(SourceActor* actor, uint64_t delay_ns) {
    SourceActorAwait* pending = &actor->awaiting;
    OresNativeWakeTicket timer;
    ensure(!pending->timer.slot_generation);
    if (!ores_native_vm_actor_reserve_wake(group.vm, ORES_NATIVE_VM_MAIN,
            actor->ref, actor->ref, 2, pending->frame.turn.generation,
            pending->code_generation, pending->next_step, &timer))
        return 0;
    if (!ores_native_vm_actor_transfer_wake(group.vm, ORES_NATIVE_VM_MAIN, timer)) {
        (void)ores_native_vm_actor_cancel_wake(group.vm, ORES_NATIVE_VM_MAIN, timer);
        return 0;
    }
    if (!ores_native_vm_actor_arm_wake_timer(group.vm, ORES_NATIVE_VM_MAIN, timer, delay_ns)) {
        (void)ores_native_vm_actor_abort_transferred_wake(group.vm, ORES_NATIVE_VM_MAIN, timer);
        return 0;
    }
    /* Publication can race this assignment. The actor's physical TASK
     * claim prevents a WAKE from entering until this turn has returned. */
    pending->timer = timer;
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    atomic_fetch_add_explicit(&actor->test_timer_arms, 1, memory_order_release);
#endif
    return 1;
}

static void run_child_task(void* raw, size_t slot, uint64_t generation) {
    ensure(raw == &group && slot != SOURCE_GROUP_ROOT_SLOT);
    SourceActor* actor = lookup(slot);
    SourceActorAwait* pending = &actor->awaiting;
    if (!pending->data.execution_id || generation != pending->frame.turn.generation) return;
    ensure(pending->code_generation == atomic_load_explicit(&actor->adopted_generation, memory_order_acquire));
    if (actor->host_read.fd >= 0) {
        if (!ores_native_vm_actor_transfer_wake(group.vm, ORES_NATIVE_VM_MAIN, pending->wake))
            return;
        const int armed = ores_native_vm_actor_arm_wake_io_with_deadline(
            group.vm, ORES_NATIVE_VM_MAIN, pending->wake, actor->host_read.fd,
            ORES_NATIVE_IO_READABLE, actor->host_read.timeout_ns);
        if (!armed) publish_child_result(actor, 0);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
        else atomic_fetch_add_explicit(&actor->test_io_arms, 1, memory_order_release);
#endif
        return;
    }
    if (pending->next_step < pending->route.step_count) {
        const OresSourceActorTaskStep step = pending->route.steps[pending->next_step++];
        const int admitted = step.kind == ORES_SOURCE_ACTOR_TASK_SLEEP
            ? arm_child_timer(actor, step.delay_ns)
            : ores_native_vm_try_schedule_cooperation(group.vm, ORES_NATIVE_VM_MAIN,
                actor->ref, generation) == ORES_NATIVE_TASK_ACCEPTED;
        if (!admitted) fail_child_task(actor);
        return;
    }
    if (!ores_native_vm_actor_transfer_wake(group.vm, ORES_NATIVE_VM_MAIN, pending->wake))
        return; /* STOP cleanup owns the suspended frame and the reserved wake. */

    /* The scalar operation is capture-free and needs no heap lease. The
     * parent's return slot survives in its actor arena across TASK and WAKE. */
    int64_t value = 0;
    SourceCallback scope;
    enter_callback(&scope, actor, 0);
    const int ok = pending->route.body(&value);
    current_callback = NULL;
    if (scope.panicked) {
        /* We own the transferred external ticket. No result WAKE will run.
         * Retire it and unwind the parked frame under this physical claim.
         * Completing the receipt consumes any prepaid STOP cleanup turn. */
        ensure(ores_native_vm_actor_abort_transferred_wake(
            group.vm, ORES_NATIVE_VM_MAIN, pending->wake));
        claim_child_frame(actor, pending);
        ensure(ores_logical_frames_v1_release(actor->logical_frames, pending->continuation_pin));
        ensure(ores_logical_frames_v1_cancel(actor->logical_frames, pending->frame.turn));
        OresNativeRetainedDataTicket data = pending->data;
        *pending = (SourceActorAwait){0};
        ensure(ores_native_vm_complete_retained_data(group.vm, ORES_NATIVE_VM_MAIN, data));
        finish_message(actor, 0, ORES_SOURCE_ACTOR_FAILURE_PANIC);
        return;
    }
    if (ok) {
        claim_child_frame(actor, pending);
        ensure(ores_logical_frames_v1_write(
            actor->logical_frames, pending->frame, 0, &value, sizeof(value)));
        ensure(ores_logical_frames_v1_park(actor->logical_frames, pending->frame.turn));
    }
    publish_child_result(actor, ok);
}

static void cancel_child_task(void* raw, size_t slot, uint64_t generation) {
    /* TASK owns no separate resource while queued. The retained DATA
     * cleanup callback alone drops the continuation and its wake escrow. */
    ensure(raw == &group && slot != SOURCE_GROUP_ROOT_SLOT && generation);
}

static int read_host_socket(SourceActor* actor, OresNativeWakeTicket wake, int64_t* result) {
#if defined(ORES_SOURCE_HOST_SOCKET)
    const uint32_t events = ores_native_vm_actor_current_wake_io_events(
        group.vm, ORES_NATIVE_VM_MAIN, wake);
    if (!events) {
        *result = -1;
        return 1;
    }
    unsigned char byte = 0;
    const ssize_t received = recv(actor->host_read.fd, &byte, sizeof(byte), MSG_DONTWAIT);
    if (received < 0) return 0;
    *result = received == 0 ? -2 : (int64_t)byte;
    return 1;
#else
    (void)actor; (void)wake; (void)result;
    return 0;
#endif
}

static void resume_child_wait(void* raw, size_t slot,
        OresNativeWakeTicket wake, OresNativeWakeOutcome outcome) {
    ensure(raw == &group && slot != SOURCE_GROUP_ROOT_SLOT);
    SourceActor* actor = lookup(slot);
    const SourceActorAwait pending = actor->awaiting;
    if (!pending.data.execution_id
        || atomic_load_explicit(&actor->stop_requested, memory_order_acquire)) return;
    ensure(pending.code_generation == atomic_load_explicit(&actor->adopted_generation, memory_order_acquire));
    if (wake.code_generation != pending.code_generation) return;
    if (pending.timer.slot_generation && wake.slot == pending.timer.slot
            && wake.slot_generation == pending.timer.slot_generation) {
        ensure(ores_native_vm_actor_is_current_wake(group.vm, ORES_NATIVE_VM_MAIN, pending.timer));
        actor->awaiting.timer = (OresNativeWakeTicket){0};
        if (outcome != ORES_NATIVE_WAKE_READY ||
                ores_native_vm_try_schedule_task(group.vm, ORES_NATIVE_VM_MAIN,
                    actor->ref, pending.frame.turn.generation) != ORES_NATIVE_TASK_ACCEPTED)
            fail_child_task(actor);
        return;
    }
    ensure(wake.slot == pending.wake.slot && wake.slot_generation == pending.wake.slot_generation);
    ensure(ores_native_vm_actor_is_current_wake(group.vm, ORES_NATIVE_VM_MAIN, pending.wake));
    /* STOP can revoke READY authority while this callback still owns the
     * physical actor turn. Leave the frame parked for the cleanup turn. */
    if (outcome == ORES_NATIVE_WAKE_READY &&
            !ores_native_vm_actor_is_current_ready_wake(group.vm, ORES_NATIVE_VM_MAIN, pending.wake))
        return;
    claim_child_frame(actor, &pending);
    uint64_t failure = ORES_SOURCE_ACTOR_FAILURE_TASK;
    int64_t value = 0;
    if (outcome == ORES_NATIVE_WAKE_READY) {
        int ready = 1;
        if (actor->host_read.fd >= 0) {
            ready = read_host_socket(actor, wake, &value);
        } else {
            ensure(ores_logical_frames_v1_read(
                actor->logical_frames, pending.frame, 0, &value, sizeof(value)));
        }
        if (ready) {
            SourceCallback scope;
            enter_callback(&scope, actor, 0);
            value = pending.route.resume(value);
            current_callback = NULL;
            failure = scope.panicked ? ORES_SOURCE_ACTOR_FAILURE_PANIC : 0;
        }
    }
    /* The scalar continuation has returned; no capture destructor is implied. */
    ensure(ores_logical_frames_v1_release(actor->logical_frames, pending.continuation_pin));
    ensure(ores_logical_frames_v1_pop(actor->logical_frames, pending.frame));
    ensure(ores_logical_frames_v1_end(actor->logical_frames, pending.frame.turn));
    actor->awaiting = (SourceActorAwait){0};
    ensure(ores_native_vm_complete_retained_data(group.vm, ORES_NATIVE_VM_MAIN, pending.data));
    finish_message(actor, value, failure);
}

static int cleanup_child_wait(void* raw, size_t slot, OresNativeRetainedDataTicket ticket) {
    ensure(raw == &group && slot != SOURCE_GROUP_ROOT_SLOT);
    SourceActor* actor = lookup(slot);
    const SourceActorAwait pending = actor->awaiting;
    if (!pending.data.execution_id || pending.data.execution_id != ticket.execution_id
        || pending.data.slot_generation != ticket.slot_generation
        || pending.data.slot != ticket.slot) return 0;
    (void)ores_native_vm_actor_cancel_wake(group.vm, ORES_NATIVE_VM_MAIN, pending.wake);
    if (actor->host_read.fd >= 0)
        (void)ores_native_vm_actor_abort_transferred_wake(
            group.vm, ORES_NATIVE_VM_MAIN, pending.wake);
    if (pending.timer.slot_generation)
        (void)ores_native_vm_actor_abort_transferred_wake(group.vm, ORES_NATIVE_VM_MAIN, pending.timer);
    claim_child_frame(actor, &pending);
    if (!ores_logical_frames_v1_release(actor->logical_frames, pending.continuation_pin)) return 0;
    if (!ores_logical_frames_v1_cancel(actor->logical_frames, pending.frame.turn)) return 0;
    actor->awaiting = (SourceActorAwait){0};
    return 1;
}

/* Runs on the actor's own scheduler lane, before a DATA turn and outside any
 * guest frame: the previous image has no frame of this actor left on stack.
 * Mail admitted before publication is processed by the adopted image (same
 * state schema and DATA protocol are required at publication). */
typedef struct {
    AttoActorStateMigrateV1 inner;
    void* inner_context;
    int64_t* before;        /* malloc'd copy of the old fields, or NULL */
    uint64_t count;
} EvidenceMigrate;

/* Records exactly what the migrator reads, then delegates. */
static int evidence_migrate(void* raw, const int64_t* old_fields, uint64_t old_count,
                            int64_t* new_fields, uint64_t new_count) {
    EvidenceMigrate* w = (EvidenceMigrate*)raw;
    if (!w->before) w->before = (int64_t*)malloc((old_count ? old_count : 1) * sizeof(int64_t));
    else if (w->count != old_count) return 1;     /* pre-read disagrees with migrator input */
    if (w->before) {
        memcpy(w->before, old_fields, old_count * sizeof(int64_t));
        w->count = old_count;
    }
    return w->inner(w->inner_context, old_fields, old_count, new_fields, new_count);
}

/* On the actor lane, no heap entered. After a refusal the old heap is still
 * live, so re-read its first `count` fields through an ordinary turn. */
static void capture_evidence(SourceActor* instance, EvidenceMigrate* w, int status) {
    int64_t* after = NULL;
    if (w->before && status != ATTO_ACTOR_HEAP_UPGRADE_OK) {
        after = (int64_t*)malloc((w->count ? w->count : 1) * sizeof(int64_t));
        if (after) {
            OresActorTurn t = ores_actor_i64_heap_enter(instance->heap, instance->id, 1);
            for (uint64_t i = 0; i < w->count; ++i)
                after[i] = ores_actor_i64_heap_field_read(instance->heap, t.domain, t.epoch, i);
            ores_actor_i64_heap_leave(instance->heap, t);
        }
    }
    group_lock();
    free(instance->evidence_before);
    free(instance->evidence_after);
    instance->evidence_before = w->before;
    instance->evidence_after = after;
    instance->evidence_count = w->before ? w->count : 0;
    instance->evidence_after_valid = after != NULL;
    group_unlock();
}

static void publish_adopted(SourceActor* instance, uint64_t generation) {
    atomic_store_explicit(&instance->adopted_successful,
        atomic_load_explicit(&instance->successful, memory_order_relaxed), memory_order_relaxed);
    atomic_store_explicit(&instance->adopted_failed,
        atomic_load_explicit(&instance->failed, memory_order_relaxed), memory_order_relaxed);
    atomic_store_explicit(&instance->adopted_generation, generation, memory_order_release);
}

static void adopt_pending_code(SourceActor* instance) {
    if (!atomic_load_explicit(&instance->route_pending, memory_order_acquire)) return;
    group_lock();
    AttoActorCodeLeaseV1* previous = instance->code_lease;
    const OresSourceActorMessage handler = instance->pending_on_message;
    AttoActorCodeLeaseV1* lease = instance->pending_lease;
    ensure(!instance->awaiting.data.execution_id);
    if (instance->task_body) {
        /* Task routes are code-only (publish_route refuses task actors). */
        ensure(!instance->pending_migrate);
        ensure(instance->pending_task_route.body && instance->pending_task_route.resume);
        instance->task_body = instance->pending_task_route.body;
        instance->task_resume = instance->pending_task_route.resume;
        instance->task_steps = instance->pending_task_route.steps;
        instance->task_step_count = (size_t)instance->pending_task_route.step_count;
    }
    instance->pending_task_route = (AttoActorTaskRouteV1){0};
    const uint64_t generation = instance->pending_generation;
    const AttoActorStateMigrateV1 migrate = instance->pending_migrate;
    void* const migrate_context = instance->pending_migrate_context;
    const unsigned char* const new_mutable = instance->pending_new_mutable;
    const uint64_t new_fields = instance->pending_new_fields;
    const uint64_t new_slots = instance->pending_new_slots;
    const uint64_t budget = instance->pending_budget;
    const uint64_t old_fields = instance->pending_old_fields;
    instance->pending_on_message = NULL;
    instance->pending_lease = NULL;
    instance->pending_generation = 0;
    instance->pending_migrate = NULL;
    instance->pending_migrate_context = NULL;
    instance->pending_new_mutable = NULL;
    atomic_store_explicit(&instance->route_pending, 0, memory_order_release);
    if (!migrate) {
        if (!instance->task_body) instance->on_message = handler;
        instance->code_lease = lease;
        publish_adopted(instance, generation);
        atomic_store_explicit(&instance->route_failure, 0, memory_order_release);
        group_unlock();
        if (previous) previous->release(previous);
        return;
    }
    group_unlock();

    /* Schema change: on this lane, between turns, with no heap entered on the
     * carrier. Same incarnation (#662 §1); the fresh heap domain makes every
     * token minted by the old heap stale. Bounded and I/O-free by contract. */
    EvidenceMigrate wrapped = {migrate, migrate_context, NULL, 0};
    if (old_fields) {
        /* Read the old heap BEFORE the migration call, so a refusal that
         * happens before the migrator runs (e.g. over budget) has evidence. */
        wrapped.before = (int64_t*)malloc(old_fields * sizeof(int64_t));
        if (wrapped.before) {
            OresActorTurn t = ores_actor_i64_heap_enter(instance->heap, instance->id, 1);
            for (uint64_t i = 0; i < old_fields; ++i)
                wrapped.before[i] = ores_actor_i64_heap_field_read(instance->heap, t.domain, t.epoch, i);
            ores_actor_i64_heap_leave(instance->heap, t);
            wrapped.count = old_fields;
        }
    }
    OresActorI64Heap* next = NULL;
    const int status = atto_actor_heap_migrate_budgeted_v1(instance->heap, instance->id, 1, 1,
        new_slots, new_fields, new_mutable, evidence_migrate, &wrapped, budget, &next);
    capture_evidence(instance, &wrapped, status);

    group_lock();
    AttoActorCodeLeaseV1* superseded = NULL;
    if (status == ATTO_ACTOR_HEAP_UPGRADE_OK) {
        instance->heap = next;            /* old heap already scrubbed + freed */
        instance->fields = new_slots;
        instance->on_message = handler;
        instance->code_lease = lease;
        publish_adopted(instance, generation);
        atomic_store_explicit(&instance->route_failure, 0, memory_order_release);
        lease = NULL;
    } else {
        /* Old heap and old route stay live and admissible. A route published
         * after this one assumed the migrated layout, so it is dropped too. */
        atomic_store_explicit(&instance->route_failure, status, memory_order_release);
        instance->failure_settled = 0;
        superseded = instance->pending_lease;
        instance->pending_on_message = NULL;
        instance->pending_lease = NULL;
        instance->pending_migrate = NULL;
        atomic_store_explicit(&instance->route_pending, 0, memory_order_release);
        instance->published_slots = instance->fields;
        previous = NULL;
    }
    group_unlock();
    if (previous) previous->release(previous);
    if (lease) lease->release(lease);
    if (superseded) superseded->release(superseded);
}

/* Called only from the VM's serial DATA delivery callback. Each occupied
 * slot has exactly one admitted message. STOP shares the publication gate. */
static void deliver_protocol(SourceActor* actor, uint64_t ticket) {
    group_lock();
    SourceProtocol* protocol = actor->protocol;
    ensure(ticket && ticket <= SOURCE_GROUP_MAILBOX);
    SourceProtocolFrame* frame = &protocol->pending[ticket - 1];
    ensure(frame->occupied && protocol->pending_count);
    ensure(protocol->receipt_count < SOURCE_GROUP_MAILBOX);
    const uint16_t source = protocol->state;
    uint16_t destination = source;
    int64_t staged = protocol->value;
    unsigned status = protocol_transition(protocol, frame, &destination, &staged);
    if (status == PROTOCOL_COMMITTED) {
        if (atomic_load_explicit(&actor->stop_requested, memory_order_acquire)) {
            status = PROTOCOL_INTERRUPTED;
            destination = source;
        } else {
            protocol->state = destination;
            protocol->value = staged;
        }
    }
    frame->occupied = 0;
    --protocol->pending_count;

    const size_t tail = (protocol->receipt_head + protocol->receipt_count) % SOURCE_GROUP_MAILBOX;
    uint8_t* receipt = protocol->receipts[tail];
    memcpy(receipt, "ATPR\1", 5);
    protocol_write_u64(receipt + 5, actor->id);
    protocol_write_u64(receipt + 13, 1);
    protocol_write_u64(receipt + 21, ++protocol->turn);
    receipt[29] = (uint8_t)status;
    protocol_write_u16(receipt + 30, source);
    protocol_write_u16(receipt + 32, destination);
    ++protocol->receipt_count;
    ensure(pthread_cond_broadcast(&group.protocol_receipt_ready) == 0);
    atomic_fetch_add_explicit(&actor->successful, 1, memory_order_release);
    atomic_fetch_add_explicit(&actor->processed, 1, memory_order_release);
    group_unlock();
}

static void deliver(void* raw, size_t slot, uint64_t payload) {
    ensure(raw == &group && slot != SOURCE_GROUP_ROOT_SLOT);
    SourceActor* instance = lookup(slot);
    ensure(atomic_load_explicit(
        &instance->initialized, memory_order_acquire) == 1);
    if (instance->protocol) {
        deliver_protocol(instance, payload);
        return;
    }
    adopt_pending_code(instance);
    if (instance->task_resume) {
        suspend_for_child(instance);
        return;
    }
    ensure(instance->on_message != NULL);
    OresActorTurn turn =
        ores_actor_i64_heap_enter(instance->heap, instance->id, 1);
    int64_t result = 0;
    int succeeded = 0;
    uint64_t failure = ORES_SOURCE_ACTOR_FAILURE_FRAME;

    /* This scalar ABI serializes source receiver turns on the scheduler lane.
     * A successful native callback can return zero; zero is never our
     * failure sentinel. Admission and frame drop status decide success. */
    frame_failure_code = 0;
    succeeded = !atomic_load_explicit(&instance->logical_frame_failed, memory_order_acquire)
        && invoke_scalar_frame(instance, instance->logical_frames, instance->id, 1,
                               instance->heap, turn, instance->on_message, (int64_t)payload, &result);
    if (!succeeded) {
        if (frame_failure_code) failure = frame_failure_code;
        atomic_store_explicit(&instance->logical_frame_failed, 1, memory_order_release);
    }
    ores_actor_i64_heap_leave(instance->heap, turn);

    finish_message(instance, result, succeeded ? 0 : failure);
}

/* Typed priority CONTROL belongs to the root supervisor's actor lane.
 * Do not look up freed child pointers: only immutable scheduler identities
 * and the typed, runtime-issued terminal envelope cross this boundary.
 * Policy-driven automatic restart is a separate compiler/runtime milestone.
 */
static void source_supervisor_notice(
        void* raw, size_t parent_slot, OresNativeActorTerminalFailure failure) {
    ensure(raw == &group && parent_slot == SOURCE_GROUP_ROOT_SLOT);
    ensure(failure.child.scheduler_domain == group.root_ref.scheduler_domain
        && failure.child.actor_slot < SOURCE_GROUP_ROOT_SLOT
        && failure.child.generation != 0 && failure.correlation != 0);
    if (failure.kind == ORES_NATIVE_CONTROL_PANIC) {
        ensure(failure.failure_code != 0);
        atomic_store_explicit(&group.last_panic_code,
                              failure.failure_code, memory_order_release);
        atomic_fetch_add_explicit(
            &group.terminal_panic_notices, 1, memory_order_release);
    } else {
        ensure(failure.kind == ORES_NATIVE_CONTROL_STOPPED
            && failure.failure_code == 0);
        atomic_fetch_add_explicit(
            &group.terminal_stopped_notices, 1, memory_order_release);
    }
    atomic_fetch_add_explicit(&group.terminal_notices, 1, memory_order_release);
}

static void close_group_storage_locked(void) {
    ensure(ores_native_vm_close(group.vm));
    group.vm = NULL;
    group.io_enabled = 0;
    group.root_ref = (OresNativeActorRef){0, 0, 0};
    ensure(ores_native_continuation_store_close(group.continuations));
    group.continuations = NULL;
    ensure(ores_native_execution_context_store_close(group.executions));
    group.executions = NULL;
}

static int open_group_locked(int require_io) {
    ensure(!group.vm && !group.executions && !group.continuations);
    ensure(group.live == 0 && group.next_slot == 0 && group.peak == 0);
    ensure(group.pending_ready == NULL && group.pending_done == NULL);
    atomic_store_explicit(&group.terminal_notices, 0, memory_order_release);
    atomic_store_explicit(&group.terminal_panic_notices, 0, memory_order_release);
    atomic_store_explicit(&group.terminal_stopped_notices, 0, memory_order_release);
    atomic_store_explicit(&group.last_panic_code, 0, memory_order_release);

    /*
     * Live trace stores are process-local runtime metadata. They hold logical
     * values/handles only and outlive individual worker stacks.
     */
    group.executions =
        ores_native_execution_context_store_open(SOURCE_TRACE_EXECUTIONS);
    ensure(group.executions != NULL);
    group.continuations = ores_native_continuation_store_open(
        SOURCE_TRACE_CONTINUATIONS, group.executions);
    ensure(group.continuations != NULL);
    /* The traced source compiler emits one bootstrap image. Register that
     * image with the runtime before any actor or continuation is admitted. */
    ensure(ores_native_continuation_store_rotate_code_generation(
        group.continuations, SOURCE_ACTOR_BOOTSTRAP_CODE_GENERATION));

    OresNativeVMConfig cfg = {0};
    for (int i = 0; i < ORES_NATIVE_VM_DOMAIN_COUNT; ++i) {
        cfg.domains[i].actor_slots =
            i == ORES_NATIVE_VM_MAIN ? SOURCE_GROUP_SLOTS : 1;
        cfg.domains[i].mailbox_capacity =
            i == ORES_NATIVE_VM_MAIN ? SOURCE_GROUP_MAILBOX : 1;
        cfg.domains[i].carrier_workers =
            i == ORES_NATIVE_VM_MAIN ? SOURCE_GROUP_CARRIERS : 1;
        cfg.domains[i].on_message = deliver;
        cfg.domains[i].on_control = initialize;
        cfg.domains[i].on_failure = source_supervisor_notice;
        cfg.domains[i].context = &group;
    }
    OresNativeVMWakeConfig wakes = {0};
    OresNativeVMTaskConfig tasks = {0};
    wakes.domains[ORES_NATIVE_VM_MAIN] = resume_child_wait;
    tasks.on_task[ORES_NATIVE_VM_MAIN] = run_child_task;
    tasks.on_task_cancel[ORES_NATIVE_VM_MAIN] = cancel_child_task;
    group.vm = ores_native_vm_open_with_wakes_and_tasks(&cfg, &wakes, &tasks);
    ensure(group.vm != NULL);
    /* A retained receive has at most one armed child timer. */
    ensure(ores_native_vm_configure_timers(group.vm, ORES_NATIVE_VM_MAIN, SOURCE_GROUP_ROOT_SLOT));
    group.io_enabled = ores_native_vm_configure_io(
        group.vm, ORES_NATIVE_VM_MAIN, SOURCE_GROUP_ROOT_SLOT);
    if (require_io && !group.io_enabled) {
        close_group_storage_locked();
        return 0;
    }
    ensure(ores_native_vm_configure_retained_cleanup(
        group.vm, ORES_NATIVE_VM_MAIN, cleanup_child_wait));
    /* Match the Java VM CONTROL bootstrap barrier: one native master loop is
     * running before the root actor can admit work. It only signals scheduler
     * conditions; constructor/guest execution stays on bounded carriers. */
    ensure(ores_native_vm_start_main_control_loop(group.vm));

    /*
     * The compiler-generated top-level continuation owns one reserved logical
     * actor lane. It is metadata-only until an await schedules CONTROL.
     */
    group.root_ref = ores_native_vm_spawn(
        group.vm, ORES_NATIVE_VM_MAIN, SOURCE_GROUP_ROOT_SLOT);
    ensure(group.root_ref.scheduler_domain
        && group.root_ref.actor_slot == SOURCE_GROUP_ROOT_SLOT);

#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    for (int i = 0; i < ORES_NATIVE_VM_DOMAIN_COUNT; ++i)
        ensure(ores_native_vm_started_carriers(
            group.vm, (enum OresNativeVMDomain)i) == 0);
    fprintf(stderr,
        "SOURCE_ACTOR_VM_ROUTING_VERIFIED domains=4 main=1 cold_carriers=0 root_slot=%u\n",
        SOURCE_GROUP_ROOT_SLOT);
#endif
    return 1;
}

static SourceActor* spawn_with_protocol(
        OresSourceActorInit constructor,
        OresSourceActorMessage on_message,
        OresSourceActorTaskBody task_body, OresSourceActorTaskResume task_resume,
        uint64_t fields, const OresSourceActorTaskStep* steps, size_t step_count,
        const SourceActorHostRead* host_read, SourceProtocol* protocol) {
    ensure(constructor != NULL && fields >= 1 && fields <= 4096);
    group_lock();
    if ((!group.vm && !open_group_locked(host_read != NULL)) ||
            (host_read && !group.io_enabled)) {
        group_unlock();
        return NULL;
    }
    if (host_read) {
        for (size_t i = 0; i < group.next_slot; ++i) {
            if (group.actors[i] && group.actors[i]->host_read.fd == host_read->fd) {
                group_unlock();
                return NULL;
            }
        }
    }

    ensure(group.next_slot < SOURCE_GROUP_ROOT_SLOT);
    const size_t slot = group.next_slot++;
    SourceActor* instance = NULL;
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (test_force_address_reuse && test_recycled_actor) {
        instance = test_recycled_actor;
        test_recycled_actor = NULL;
        memset(instance, 0, sizeof(*instance));
        ++test_address_reuses;
    }
#endif
    if (!instance) instance = (SourceActor*)calloc(1, sizeof(*instance));
    ensure(instance != NULL);
    instance->magic = SOURCE_ACTOR_MAGIC;
    /* Fail closed on exhaustion: never wrap/reissue an old actor ID.
     * Atomics are unnecessary because only group.mutex admits spawn. */
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (next_actor_id == 0 || next_actor_id == UINT64_MAX)
        fputs("SOURCE_ACTOR_CHECKED_ID_EXHAUSTED\n", stderr);
#endif
    ensure(next_actor_id != 0 && next_actor_id < UINT64_MAX);
    instance->id = next_actor_id++;
    instance->frame_budget = 16;
    instance->frame_policy_set = instance->lifetime_limited = 0;
    instance->lifetime_frames_left = 0;
    instance->constructor = constructor;
    instance->on_message = on_message;
    instance->fields = fields;
    instance->published_slots = fields;
    instance->pending_migrate = NULL;
    instance->pending_migrate_context = NULL;
    instance->pending_new_mutable = NULL;
    instance->pending_new_fields = 0;
    instance->pending_new_slots = 0;
    atomic_init(&instance->route_failure, 0);
    instance->code_lease = NULL;
    instance->published_generation = SOURCE_ACTOR_BOOTSTRAP_CODE_GENERATION;
    instance->pending_on_message = NULL;
    instance->pending_task_route = (AttoActorTaskRouteV1){0};
    instance->pending_lease = NULL;
    instance->pending_generation = 0;
    atomic_init(&instance->route_pending, 0);
    atomic_init(&instance->adopted_generation, SOURCE_ACTOR_BOOTSTRAP_CODE_GENERATION);
    atomic_init(&instance->adopted_successful, 0);
    atomic_init(&instance->adopted_failed, 0);
    instance->task_body = task_body;
    instance->task_resume = task_resume;
    instance->task_steps = steps;
    instance->task_step_count = step_count;
    instance->host_read = host_read ? *host_read : (SourceActorHostRead){.fd = -1};
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    atomic_init(&instance->test_timer_arms, 0);
    atomic_init(&instance->test_io_arms, 0);
#endif
    instance->protocol = protocol;

    /*
     * SourceActor is dynamically allocated. Initialize every C11 atomic
     * explicitly instead of relying on calloc byte patterns to stand in for
     * atomic object initialization.
     */
    atomic_init(&instance->initialized, 0);
    atomic_init(
        &instance->startup_state, ORES_SOURCE_ACTOR_STARTUP_PENDING);
    atomic_init(&instance->constructor_started, 0);
    atomic_init(&instance->stop_requested, 0);
    atomic_init(&instance->join_started, 0);
    atomic_init(&instance->processed, 0);
    atomic_init(&instance->successful, 0);
    atomic_init(&instance->failed, 0);
    atomic_init(&instance->failure_code, 0);
    atomic_init(&instance->last_result, 0);
    atomic_init(&instance->logical_frame_failed, 0);

    instance->heap = ores_actor_i64_heap_open(instance->id, 1, fields);
    /* Current native i64 heap is serial. One preallocated turn lane, with
     * reserved depth for future compiler-generated nested synchronous calls. */
    instance->logical_frames = ores_logical_frames_v1_open(instance->id, 1, 1, 16, 64);
    ensure(instance->logical_frames != NULL);
    group.actors[slot] = instance;
    /* Every compiler-generated source actor has a registered root supervisor
     * (host lifecycle metadata; no guest supervisor pointer). Unlike the
     * metadata-only compiler root, a source actor becomes externally
     * observable after this call, so require a live native worker (with its
     * run-loop check-in) before publishing the supervised actor handle. */
    instance->ref = ores_native_vm_spawn_supervised_ready(
        group.vm, ORES_NATIVE_VM_MAIN, slot, group.root_ref);
    ensure(instance->ref.scheduler_domain
        && instance->ref.actor_slot == slot);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (slot == 0) {
        /* Exact-source e2e receipt: the actor is not published with a
         * phantom carrier, and no other domain starts from an idle spawn. */
        ensure(ores_native_vm_started_carriers(
            group.vm, ORES_NATIVE_VM_MAIN) == 1);
        ensure(ores_native_vm_started_carriers(
            group.vm, ORES_NATIVE_VM_SHARED) == 0);
        ensure(ores_native_vm_started_carriers(
            group.vm, ORES_NATIVE_VM_TRUSTED_PRIVATE) == 0);
        ensure(ores_native_vm_started_carriers(
            group.vm, ORES_NATIVE_VM_UNTRUSTED) == 0);
        fprintf(stderr,
            "SOURCE_ACTOR_FIRST_CARRIER_READY main=1 shared=0 private=0 untrusted=0\n");
    }
#endif
    group.live++;
    if (group.live > group.peak) group.peak = group.live;

    /* CONTROL initializes the compiler-emitted actor constructor on a worker. */
    ensure(ores_native_vm_publish_control(
        group.vm, ORES_NATIVE_VM_MAIN, instance->ref, 0));
    group_unlock();
    return instance;
}

static SourceActor* spawn_actor(OresSourceActorInit constructor,
        OresSourceActorMessage on_message,
        OresSourceActorTaskBody task_body, OresSourceActorTaskResume task_resume,
        uint64_t fields, const OresSourceActorTaskStep* steps, size_t step_count,
        const SourceActorHostRead* host_read) {
    return spawn_with_protocol(constructor,on_message,task_body,task_resume,fields,steps,step_count,host_read,NULL);
}

void* oreslang_source_actor_spawn(OresSourceActorInit constructor,
        OresSourceActorMessage on_message, uint64_t fields) {
    return spawn_actor(constructor, on_message, NULL, NULL, fields, NULL, 0, NULL);
}

static void init_protocol(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch) {
    (void)heap;
    (void)domain;
    (void)epoch;
}

OresSourceActorId oreslang_source_actor_spawn_protocol_id(
        const uint8_t* plan, uint64_t length) {
    if (length > SIZE_MAX) return 0;
    SourceProtocol* protocol = protocol_open(plan, (size_t)length);
    return protocol ? spawn_with_protocol(init_protocol, NULL, NULL, NULL, 1, NULL, 0, NULL, protocol)->id : 0;
}

uint64_t oreslang_source_actor_encode_protocol_data(const uint8_t* digest,
        uint64_t tag, const int64_t* fields, uint64_t count,
        uint8_t* out, uint64_t capacity) {
    if (!digest || tag > UINT16_MAX || count > PROTOCOL_MAX_FIELDS ||
        (count && !fields) || !out || capacity < PROTOCOL_HEADER_SIZE + 8 * count)
        return 0;
    memcpy(out, "ATPM\1", 5);
    memcpy(out + 5, digest, PROTOCOL_DIGEST_SIZE);
    protocol_write_u16(out + 37, (uint16_t)tag);
    for (size_t i = 0; i < count; ++i)
        protocol_write_u64(out + PROTOCOL_HEADER_SIZE + 8 * i, (uint64_t)fields[i]);
    return PROTOCOL_HEADER_SIZE + 8 * count;
}

int oreslang_source_actor_try_send_protocol_id(OresSourceActorId id,
        const uint8_t* bytes, uint64_t length) {
    if (!bytes && length) return 0;
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(id);
    SourceProtocol* protocol = actor ? actor->protocol : NULL;
    int accepted = 0;
    if (protocol && !atomic_load_explicit(&actor->stop_requested, memory_order_acquire) &&
        protocol->pending_count + protocol->receipt_count < SOURCE_GROUP_MAILBOX &&
        protocol->turn < UINT64_MAX - protocol->pending_count) {
        size_t slot = 0;
        while (slot < SOURCE_GROUP_MAILBOX && protocol->pending[slot].occupied) ++slot;
        ensure(slot < SOURCE_GROUP_MAILBOX);
        SourceProtocolFrame* frame = &protocol->pending[slot];
        /* Copy only the maximum canonical frame. Preserve oversize as a
         * length mismatch without allocating storage proportional to input. */
        const size_t copy = length > sizeof(frame->bytes) ? sizeof(frame->bytes) : (size_t)length;
        if (copy) memcpy(frame->bytes, bytes, copy);
        frame->occupied = 1;
        frame->length = length > copy ? copy + 1 : copy;
        accepted = ores_native_vm_try_send(group.vm, ORES_NATIVE_VM_MAIN, actor->ref, slot + 1)
            == ORES_NATIVE_SEND_ACCEPTED;
        if (accepted) ++protocol->pending_count;
        else frame->occupied = 0;
    }
    group_unlock();
    return accepted;
}

int oreslang_source_actor_try_pop_protocol_receipt_id(
        OresSourceActorId id, uint8_t* out, uint64_t capacity) {
    if (!out || capacity < ORES_SOURCE_PROTOCOL_RECEIPT_SIZE) return 0;
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(id);
    SourceProtocol* protocol = actor ? actor->protocol : NULL;
    const int available = protocol && protocol->receipt_count;
    if (available) {
        memcpy(out, protocol->receipts[protocol->receipt_head], ORES_SOURCE_PROTOCOL_RECEIPT_SIZE);
        protocol->receipt_head = (protocol->receipt_head + 1) % SOURCE_GROUP_MAILBOX;
        --protocol->receipt_count;
    }
    group_unlock();
    return available;
}

int oreslang_source_actor_complete_protocol_send_id(OresSourceActorId id, int admitted) {
    /* Only the compiler-generated trusted main calls this blocking boundary. */
    struct timespec deadline;
    ensure(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 15;
    int status = 0;
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(id);
    while (admitted && actor && actor->protocol &&
            !atomic_load_explicit(&actor->stop_requested, memory_order_acquire)) {
        SourceProtocol* protocol = actor->protocol;
        if (protocol->receipt_count) {
            status = protocol->receipts[protocol->receipt_head][29];
            protocol->receipt_head = (protocol->receipt_head + 1) % SOURCE_GROUP_MAILBOX;
            --protocol->receipt_count;
            break;
        }
        if (pthread_cond_timedwait(&group.protocol_receipt_ready, &group.mutex, &deadline) != 0) break;
        actor = lookup_actor_id_locked(id);
    }
    group_unlock();
    if (!status) {
        if (oreslang_source_actor_try_request_stop_id(id)) oreslang_source_actor_join_done_id(id);
        ensure(0);
    }
    return status;
}

/* Checked identity is a minted value, not an encoded host pointer. The
 * returning caller cannot race with another actor's stop before it knows
 * the new identity, and group.mutex validates its live allocation. */
static OresSourceActorId checked_actor_id(SourceActor* actor) {
    group_lock();
    ensure(actor && actor->magic == SOURCE_ACTOR_MAGIC);
    const OresSourceActorId identity = actor->id;
    ensure(lookup_actor_id_locked(identity) == actor);
    group_unlock();
    return identity;
}

OresSourceActorId oreslang_source_actor_spawn_id(OresSourceActorInit constructor,
        OresSourceActorMessage on_message, uint64_t fields) {
    return checked_actor_id(spawn_actor(constructor, on_message, NULL, NULL, fields, NULL, 0, NULL));
}

OresSourceActorId atto_source_actor_spawn_leased_v1(OresSourceActorInit constructor,
        OresSourceActorMessage on_message, uint64_t fields, AttoActorCodeLeaseV1* lease) {
    ensure(!lease || lease->release);
    SourceActor* actor = spawn_actor(constructor, on_message, NULL, NULL, fields, NULL, 0, NULL);
    /* No one else holds this ID yet, so the incarnation cannot be stopped or
     * republished before the lease is attached; its init turn never adopts. */
    group_lock();
    ensure(actor && actor->magic == SOURCE_ACTOR_MAGIC && !actor->code_lease);
    actor->code_lease = lease;
    const OresSourceActorId identity = actor->id;
    ensure(lookup_actor_id_locked(identity) == actor);
    group_unlock();
    return identity;
}

/* The latest published migration failed, so the actor runs what it ran before. */
static int failed_migration_locked(SourceActor* actor) {
    return atomic_load_explicit(&actor->route_failure, memory_order_acquire) != 0
        && !actor->pending_on_message
        && atomic_load_explicit(&actor->adopted_generation, memory_order_acquire)
            != actor->published_generation;
}

int atto_source_actor_settle_failed_migration_v1(OresSourceActorId identity) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    const int failed = actor && failed_migration_locked(actor);
    if (failed) actor->failure_settled = 1;
    group_unlock();
    return failed;
}

/* Shared publication. `slots` is the layout the route RUNS on: for a
 * code-only route it must equal the latest published layout; for a
 * migrating route `old_slots` must equal it and `slots` becomes the new one. */
static int publish_route(
        OresSourceActorId identity, OresSourceActorMessage on_message,
        uint64_t old_slots, uint64_t slots, uint64_t new_fields,
        const unsigned char* new_mutable, AttoActorStateMigrateV1 migrate, void* context,
        uint64_t budget, uint64_t old_fields,
        AttoActorCodeLeaseV1* lease, uint64_t expected_generation, uint64_t* out_generation) {
    if (!on_message || !out_generation || (lease && !lease->release) || !slots)
        return ATTO_ACTOR_CODE_SHAPE_MISMATCH;
    AttoActorCodeLeaseV1* superseded = NULL;
    int status = ATTO_ACTOR_CODE_OK;
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    if (!actor
        || atomic_load_explicit(&actor->stop_requested, memory_order_acquire)
        || atomic_load_explicit(&actor->join_started, memory_order_acquire)) {
        status = ATTO_ACTOR_CODE_BAD_ACTOR;
    } else if (actor->task_body || !actor->on_message) {
        /* A suspended Task continuation belongs to the image that created
         * it; cross-image resume is not part of v1. */
        status = ATTO_ACTOR_CODE_UNSUPPORTED;
    } else if (actor->pending_migrate) {
        /* Never drop an unadopted schema migration: later routes were
         * validated against its layout. Retry after the actor's next turn. */
        status = ATTO_ACTOR_CODE_MIGRATION_PENDING;
    } else if (failed_migration_locked(actor) && !actor->failure_settled) {
        status = ATTO_ACTOR_CODE_MIGRATION_FAILED;
    } else if (old_slots != actor->published_slots ||
        (lease && (lease == actor->code_lease || lease == actor->pending_lease))) {
        /* Each admitted route owns a distinct one-shot lease. Reusing the
         * same object would let supersession/adoption release a live route. */
        status = ATTO_ACTOR_CODE_SHAPE_MISMATCH;
    } else if (expected_generation != actor->published_generation) {
        status = ATTO_ACTOR_CODE_STALE_GENERATION;
    } else if (actor->published_generation >= UINT64_MAX - 1) {
        status = ATTO_ACTOR_CODE_EXHAUSTED;
    } else {
        const uint64_t next = actor->published_generation + 1;
        superseded = actor->pending_lease;
        actor->pending_on_message = on_message;
        actor->pending_lease = lease;
        actor->pending_generation = next;
        actor->pending_migrate = migrate;
        actor->pending_migrate_context = context;
        actor->pending_new_mutable = new_mutable;
        actor->pending_new_fields = new_fields;
        actor->pending_new_slots = slots;
        actor->pending_budget = budget;
        actor->pending_old_fields = old_fields;
        actor->published_slots = slots;
        actor->published_generation = next;
        actor->failure_settled = 0;
        atomic_store_explicit(&actor->route_pending, 1, memory_order_release);
        *out_generation = next;
    }
    group_unlock();
    if (superseded) superseded->release(superseded);
    return status;
}

int atto_source_actor_publish_code_v1(
        OresSourceActorId identity, OresSourceActorMessage on_message, uint64_t fields,
        AttoActorCodeLeaseV1* lease, uint64_t expected_generation,
        uint64_t* out_generation) {
    return publish_route(identity, on_message, fields, fields, 0, NULL, NULL, NULL,
                         UINT64_MAX, 0, lease, expected_generation, out_generation);
}

int atto_source_actor_publish_migration_v1(
        OresSourceActorId identity, OresSourceActorMessage on_message,
        uint64_t old_slots, uint64_t new_slots, uint64_t new_fields,
        const unsigned char* new_field_mutable,
        AttoActorStateMigrateV1 migrate, void* context,
        AttoActorCodeLeaseV1* lease, uint64_t expected_generation,
        uint64_t* out_generation) {
    return atto_source_actor_publish_migration_budgeted_v1(identity, on_message, old_slots,
        0, new_slots, new_fields, new_field_mutable, migrate, context, UINT64_MAX,
        lease, expected_generation, out_generation);
}

int atto_source_actor_publish_migration_budgeted_v1(
        OresSourceActorId identity, OresSourceActorMessage on_message,
        uint64_t old_slots, uint64_t old_fields, uint64_t new_slots, uint64_t new_fields,
        const unsigned char* new_field_mutable,
        AttoActorStateMigrateV1 migrate, void* context, uint64_t budget_bytes,
        AttoActorCodeLeaseV1* lease, uint64_t expected_generation,
        uint64_t* out_generation) {
    if (!migrate || !new_field_mutable || !new_fields || new_fields > new_slots
        || old_fields > old_slots)
        return ATTO_ACTOR_CODE_SHAPE_MISMATCH;
    return publish_route(identity, on_message, old_slots, new_slots, new_fields,
                         new_field_mutable, migrate, context, budget_bytes, old_fields,
                         lease, expected_generation, out_generation);
}

uint64_t atto_source_actor_migration_staged_bytes_v1(
        OresSourceActorId identity, uint64_t new_slots, uint64_t new_fields) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    const uint64_t bytes = actor
        ? atto_actor_heap_migrate_staged_bytes_v1(actor->heap, new_slots, new_fields) : 0;
    group_unlock();
    return bytes;
}

int atto_source_actor_code_evidence_v1(
        OresSourceActorId identity, AttoActorCodeEvidenceV1* out) {
    if (!out) return 0;
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    if (actor) {
        /* Adoption happens under group.mutex, so the generation and its
         * counter bases are one consistent snapshot. */
        out->published = actor->published_generation;
        out->adopted = atomic_load_explicit(&actor->adopted_generation, memory_order_acquire);
        out->succeeded = atomic_load_explicit(&actor->successful, memory_order_acquire)
            - atomic_load_explicit(&actor->adopted_successful, memory_order_relaxed);
        out->failed = atomic_load_explicit(&actor->failed, memory_order_acquire)
            - atomic_load_explicit(&actor->adopted_failed, memory_order_relaxed);
        out->route_failure = atomic_load_explicit(&actor->route_failure, memory_order_acquire);
        out->stopped = atomic_load_explicit(&actor->stop_requested, memory_order_acquire)
            || atomic_load_explicit(&actor->join_started, memory_order_acquire);
    }
    group_unlock();
    return actor != NULL;
}

int atto_source_actor_route_failure_v1(OresSourceActorId identity) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    const int failure = actor
        ? atomic_load_explicit(&actor->route_failure, memory_order_acquire) : -1;
    group_unlock();
    return failure;
}

static int task_route_valid(AttoActorTaskRouteV1 route) {
    if (!route.body || !route.resume || route.step_count > ORES_SOURCE_ACTOR_TASK_MAX_STEPS
        || (!!route.steps != !!route.step_count)) return 0;
    for (uint64_t i = 0; i < route.step_count; ++i) {
        const OresSourceActorTaskStep step = route.steps[i];
        if (step.kind != ORES_SOURCE_ACTOR_TASK_SLEEP &&
            (step.kind != ORES_SOURCE_ACTOR_TASK_COOPERATE || step.delay_ns)) return 0;
    }
    return 1;
}

OresSourceActorId atto_source_actor_spawn_task_leased_v1(
        OresSourceActorInit initializer, uint64_t fields,
        AttoActorTaskRouteV1 route, AttoActorCodeLeaseV1* lease) {
    ensure(task_route_valid(route) && (!lease || lease->release));
    SourceActor* actor = spawn_actor(initializer, NULL, route.body, route.resume,
        fields, route.steps, (size_t)route.step_count, NULL);
    /* Caller pin protects initialization until transferred. No DATA can be
     * admitted by a caller before this identity is returned. */
    group_lock();
    ensure(actor && actor->magic == SOURCE_ACTOR_MAGIC && !actor->code_lease);
    actor->code_lease = lease;
    const OresSourceActorId identity = actor->id;
    ensure(lookup_actor_id_locked(identity) == actor);
    group_unlock();
    return identity;
}

int atto_source_actor_publish_task_code_v1(
        OresSourceActorId identity, uint64_t fields, AttoActorTaskRouteV1 route,
        AttoActorCodeLeaseV1* lease, uint64_t expected_generation,
        uint64_t* out_generation) {
    if (!out_generation || (lease && !lease->release) || !task_route_valid(route))
        return ATTO_ACTOR_CODE_SHAPE_MISMATCH;
    AttoActorCodeLeaseV1* superseded = NULL;
    int status = ATTO_ACTOR_CODE_OK;
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    if (!actor || atomic_load_explicit(&actor->stop_requested, memory_order_acquire)
        || atomic_load_explicit(&actor->join_started, memory_order_acquire)) {
        status = ATTO_ACTOR_CODE_BAD_ACTOR;
    } else if (!actor->task_body || actor->on_message) {
        status = ATTO_ACTOR_CODE_UNSUPPORTED;
    } else if (fields != actor->fields ||
        (lease && (lease == actor->code_lease || lease == actor->pending_lease))) {
        /* Each admitted route owns a distinct one-shot lease. Reusing the
         * same object would let supersession/adoption release a live route. */
        status = ATTO_ACTOR_CODE_SHAPE_MISMATCH;
    } else if (expected_generation != actor->published_generation) {
        status = ATTO_ACTOR_CODE_STALE_GENERATION;
    } else if (actor->published_generation >= UINT64_MAX - 1) {
        status = ATTO_ACTOR_CODE_EXHAUSTED;
    } else {
        const uint64_t next = actor->published_generation + 1;
        superseded = actor->pending_lease;
        actor->pending_task_route = route;
        actor->pending_lease = lease;
        actor->pending_generation = next;
        actor->published_generation = next;
        atomic_store_explicit(&actor->route_pending, 1, memory_order_release);
        *out_generation = next;
    }
    group_unlock();
    if (superseded) superseded->release(superseded);
    return status;
}

int atto_source_actor_code_generation_v1(
        OresSourceActorId identity, uint64_t* published, uint64_t* adopted) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    if (actor) {
        if (published) *published = actor->published_generation;
        if (adopted) *adopted = atomic_load_explicit(
            &actor->adopted_generation, memory_order_acquire);
    }
    group_unlock();
    return actor != NULL;
}

#ifdef ORESLANG_SOURCE_ACTOR_TESTING
int oreslang_source_actor_test_fail_frame_admission(OresSourceActorId identity) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    const int armed = actor && !atomic_load_explicit(
        &actor->stop_requested, memory_order_acquire);
    if (armed) {
        atomic_store_explicit(&actor->logical_frame_failed, 1, memory_order_release);
    }
    group_unlock();
    return armed;
}
#endif

OresSourceActorId oreslang_source_actor_spawn_task_id(OresSourceActorInit constructor,
        OresSourceActorTaskBody body, OresSourceActorTaskResume resume, uint64_t fields) {
    ensure(body && resume);
    return checked_actor_id(spawn_actor(constructor, NULL, body, resume, fields, NULL, 0, NULL));
}
OresSourceActorId oreslang_source_actor_spawn_planned_task_id(OresSourceActorInit constructor,
        OresSourceActorTaskBody body, OresSourceActorTaskResume resume, uint64_t fields,
        const OresSourceActorTaskStep* steps, uint64_t step_count) {
    ensure(body && resume && steps && step_count && step_count <= ORES_SOURCE_ACTOR_TASK_MAX_STEPS);
    for (size_t i = 0; i < step_count; ++i)
        ensure(steps[i].kind == ORES_SOURCE_ACTOR_TASK_SLEEP ||
            (steps[i].kind == ORES_SOURCE_ACTOR_TASK_COOPERATE && !steps[i].delay_ns));
    return checked_actor_id(spawn_actor(
        constructor, NULL, body, resume, fields, steps, (size_t)step_count, NULL));
}

OresSourceActorId oreslang_source_actor_spawn_host_read_id(OresSourceActorInit constructor,
        OresSourceActorTaskResume resume, uint64_t fields, int fd, uint64_t timeout_ns) {
#if defined(ORES_SOURCE_HOST_SOCKET)
    struct sockaddr_storage address;
    socklen_t len = sizeof(address);
    int type = 0;
    socklen_t type_len = sizeof(type);
    if (!constructor || !resume || fields < 1 || fields > 4096 || timeout_ns == UINT64_MAX
            || fd < 0 || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_len) != 0
            || type != SOCK_STREAM || getpeername(fd, (struct sockaddr*)&address, &len) != 0)
        return 0;
    const SourceActorHostRead host_read = {fd, timeout_ns};
    SourceActor* actor = spawn_actor(constructor, NULL, NULL, resume, fields, NULL, 0, &host_read);
    return actor ? checked_actor_id(actor) : 0;
#else
    (void)constructor; (void)resume; (void)fields; (void)fd; (void)timeout_ns;
    return 0;
#endif
}

#ifdef ORESLANG_SOURCE_ACTOR_TESTING
uint64_t oreslang_source_actor_test_timer_arms(OresSourceActorId identity) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    const uint64_t arms = actor
        ? atomic_load_explicit(&actor->test_timer_arms, memory_order_acquire) : 0;
    group_unlock();
    return arms;
}
uint64_t oreslang_source_actor_test_io_arms(OresSourceActorId identity) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    const uint64_t arms = actor
        ? atomic_load_explicit(&actor->test_io_arms, memory_order_acquire) : 0;
    group_unlock();
    return arms;
}
#endif

OresNativeSendStatus oreslang_source_actor_send_status_id(
        OresSourceActorId identity, int64_t payload) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    const OresNativeSendStatus status = actor && (actor->on_message || actor->task_resume) ?
        ores_native_vm_try_send(
            group.vm, ORES_NATIVE_VM_MAIN, actor->ref, (uint64_t)payload)
        : ORES_NATIVE_SEND_INVALID_REF;
    group_unlock();
    return status;
}

int oreslang_source_actor_try_send_id(
        OresSourceActorId identity, int64_t payload) {
    return oreslang_source_actor_send_status_id(identity, payload)
        == ORES_NATIVE_SEND_ACCEPTED;
}

void oreslang_source_actor_send_id(
        OresSourceActorId identity, int64_t payload) {
    const int accepted = oreslang_source_actor_try_send_id(identity, payload);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (!accepted)
        fputs("SOURCE_ACTOR_CHECKED_ID_REJECTED\n", stderr);
#endif
    ensure(accepted);
}

int oreslang_source_actor_try_send(void* opaque, int64_t payload) {
    /* Serialize pointer membership and nonblocking mailbox admission with
     * join/free; never read an expired allocation before taking group.mutex. */
    group_lock();
    SourceActor* instance = live_actor_pointer_locked(opaque);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (!instance)
        fputs("SOURCE_ACTOR_LEGACY_STALE_POINTER_DENIED\n", stderr);
#endif
    const int accepted = instance && instance->magic == SOURCE_ACTOR_MAGIC
        && instance->on_message
        && !atomic_load_explicit(&instance->logical_frame_failed, memory_order_acquire)
        && !atomic_load_explicit(&instance->stop_requested, memory_order_acquire)
        && ores_native_vm_try_send(
            group.vm, ORES_NATIVE_VM_MAIN, instance->ref, (uint64_t)payload)
            == ORES_NATIVE_SEND_ACCEPTED;
    group_unlock();
    return accepted;
}

void oreslang_source_actor_send(void* opaque, int64_t payload) {
    ensure(oreslang_source_actor_try_send(opaque, payload));
}

static int source_actor_await_ready_common(
        void* opaque,
        OresSourceActorId identity,
        OresSourceActorContinuation continuation,
        OresSourceActorIdContinuation id_continuation,
        uint64_t source_token,
        int64_t* result_out) {
    ensure((continuation != NULL) != (id_continuation != NULL));
    ensure(result_out != NULL);

    ReadyAwaitFrame frame = {
        .continuation = continuation,
        .id_continuation = id_continuation,
        .actor_id = identity,
        .source_token = source_token
    };
    ensure(pthread_cond_init(&frame.completed, NULL) == 0);
    group_lock();
    SourceActor* instance = id_continuation
        ? lookup_actor_id_locked(identity)
        : live_actor_pointer_locked(opaque);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (id_continuation && !instance)
        fputs("SOURCE_ACTOR_CHECKED_ID_REJECTED\n", stderr);
#endif
    ensure(instance && instance->magic == SOURCE_ACTOR_MAGIC);
    /* No new logical observer after physical retirement authority is claimed. */
    ensure(!atomic_load_explicit(&instance->join_started, memory_order_acquire));
    frame.actor = instance;
    ensure(group.vm && group.root_ref.scheduler_domain
        && group.pending_ready == NULL && group.pending_done == NULL);
    /* Blocking occurs on this trusted outer host thread only. No carrier
     * from ANY VM domain may be parked while waiting for the root CONTROL
     * continuation to resume and drain its logical execution context. */
    OresNativeExecutionContext carrier = {0};
    for (int domain = 0; domain < ORES_NATIVE_VM_DOMAIN_COUNT; ++domain)
        ensure(!ores_native_vm_current_execution_context(
            group.vm, (enum OresNativeVMDomain)domain, &carrier));
    frame.ready_future = ores_native_vm_actor_future_open(
        group.vm,
        ORES_NATIVE_VM_MAIN,
        group.root_ref,
        SOURCE_ROOT_CONTROL_RESUME);
    ensure(frame.ready_future != NULL);
    group.pending_ready = &frame;

    /*
     * First root turn captures/suspends its scheduler-minted ExecutionId.
     * Future settlement cannot resume until this CONTROL turn has published
     * the OresNativeSuspensionLink.
     */
    ensure(ores_native_vm_publish_control(
        group.vm,
        ORES_NATIVE_VM_MAIN,
        group.root_ref,
        SOURCE_ROOT_CONTROL_SUSPEND));

    while (!frame.done)
        ensure(pthread_cond_wait(&frame.completed, &group.mutex) == 0);

    ensure(group.pending_ready == &frame);
    group.pending_ready = NULL;
    ensure(pthread_cond_broadcast(&group.observer_drained) == 0);
    const int outcome = frame.outcome;
    if (outcome == ORES_SOURCE_ACTOR_STARTUP_READY)
        *result_out = frame.result;

    ores_native_actor_future_destroy(frame.ready_future);
    ensure(ores_native_continuation_store_release(
        group.continuations, frame.link.continuation));
    ensure(ores_native_execution_context_store_live(group.executions) == 0);
    ensure(ores_native_continuation_store_live(group.continuations) == 0);
    group_unlock();

    ensure(pthread_cond_destroy(&frame.completed) == 0);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    fprintf(stderr,
        "SOURCE_AWAIT_READY_TRACE_PASS outcome=%d execution_id_persisted=1 fresh_resume=1 root_slot=%u source_token=%llu\n",
        outcome,
        SOURCE_GROUP_ROOT_SLOT,
        (unsigned long long)source_token);
#endif
    return outcome;
}

int oreslang_source_actor_await_ready_checked(
        void* opaque,
        OresSourceActorContinuation continuation,
        uint64_t source_token,
        int64_t* result_out) {
    return source_actor_await_ready_common(
        opaque, 0, continuation, NULL, source_token, result_out);
}

int oreslang_source_actor_await_ready_id_checked(
        OresSourceActorId identity,
        OresSourceActorIdContinuation continuation,
        uint64_t source_token,
        int64_t* result_out) {
    return source_actor_await_ready_common(
        NULL, identity, NULL, continuation, source_token, result_out);
}

int64_t oreslang_source_actor_await_ready_id(
        OresSourceActorId identity,
        OresSourceActorIdContinuation continuation,
        uint64_t source_token) {
    int64_t result = 0;
    const int outcome = oreslang_source_actor_await_ready_id_checked(
        identity, continuation, source_token, &result);
    /* The typed ActorTerminated guest projection is a separate language
     * addition. A failed READY must not execute the source continuation. */
    ensure(outcome == ORES_SOURCE_ACTOR_STARTUP_READY);
    return result;
}

int64_t oreslang_source_actor_await_ready(
        void* opaque,
        OresSourceActorContinuation continuation,
        uint64_t source_token) {
    int64_t result = 0;
    const int outcome = oreslang_source_actor_await_ready_checked(
        opaque, continuation, source_token, &result);
    /*
     * Existing source lowering has no typed ActorTerminated projection yet.
     * Fail closed instead of hanging or running the continuation after failed
     * readiness; checked host/runtime callers can observe the failure exactly.
     */
    ensure(outcome == ORES_SOURCE_ACTOR_STARTUP_READY);
    return result;
}

static int64_t source_actor_await_done_common(
        void* opaque,
        OresSourceActorId identity,
        OresSourceActorContinuation continuation,
        OresSourceActorIdContinuation id_continuation,
        uint64_t source_token) {
    ensure((continuation != NULL) != (id_continuation != NULL));
    DoneAwaitFrame frame = {
        .continuation = continuation,
        .id_continuation = id_continuation,
        .actor_id = identity,
        .source_token = source_token
    };
    ensure(pthread_cond_init(&frame.completed, NULL) == 0);

    group_lock();
    SourceActor* instance = id_continuation
        ? lookup_actor_id_locked(identity)
        : live_actor_pointer_locked(opaque);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (id_continuation && !instance)
        fputs("SOURCE_ACTOR_CHECKED_ID_REJECTED\n", stderr);
#endif
    ensure(instance && instance->magic == SOURCE_ACTOR_MAGIC);
    ensure(atomic_load_explicit(
        &instance->stop_requested, memory_order_acquire) == 1);
    ensure(atomic_load_explicit(
        &instance->join_started, memory_order_acquire) == 0);
    ensure(group.vm && group.root_ref.scheduler_domain
        && group.pending_ready == NULL && group.pending_done == NULL);
    /* Claim physical teardown exclusively before any unlocked suspension.
     * This prevents concurrent join from freeing the target while this
     * Future holds a logical continuation/physical target reference. */
    if (id_continuation)
        claim_actor_join_locked(instance);
    frame.actor = instance;
    OresNativeVM* vm = group.vm;
    const OresNativeActorRef target = instance->ref;
    OresNativeExecutionContext carrier = {0};
    for (int domain = 0; domain < ORES_NATIVE_VM_DOMAIN_COUNT; ++domain)
        ensure(!ores_native_vm_current_execution_context(
            vm, (enum OresNativeVMDomain)domain, &carrier));
    frame.done_future = ores_native_vm_actor_future_open(
        vm,
        ORES_NATIVE_VM_MAIN,
        group.root_ref,
        SOURCE_ROOT_CONTROL_DONE_RESUME);
    ensure(frame.done_future != NULL);
    group.pending_done = &frame;

    /*
     * Persist logical ancestry on a root CONTROL turn before waiting on the
     * target. The host waits for this acknowledgement so no continuation is
     * completed before its durable suspension link exists.
     */
    ensure(ores_native_vm_publish_control(
        vm,
        ORES_NATIVE_VM_MAIN,
        group.root_ref,
        SOURCE_ROOT_CONTROL_DONE_SUSPEND));
    while (!frame.suspend_recorded)
        ensure(pthread_cond_wait(&frame.completed, &group.mutex) == 0);
    group_unlock();

    ensure(ores_native_vm_wait_done(
        vm, ORES_NATIVE_VM_MAIN, target));

    group_lock();
    ensure(group.vm == vm && group.pending_done == &frame);
    ensure(ores_native_vm_poll_done(
        vm, ORES_NATIVE_VM_MAIN, target));
    ensure(ores_native_actor_future_status(frame.done_future)
        == ORES_NATIVE_FUTURE_PENDING);
    ensure(ores_native_actor_future_complete(
        frame.done_future, ORES_NATIVE_FUTURE_READY));

    while (!frame.done)
        ensure(pthread_cond_wait(&frame.completed, &group.mutex) == 0);

    ensure(group.pending_done == &frame);
    group.pending_done = NULL;
    ensure(pthread_cond_broadcast(&group.observer_drained) == 0);
    const int64_t result = frame.result;

    ores_native_actor_future_destroy(frame.done_future);
    ensure(ores_native_continuation_store_release(
        group.continuations, frame.link.continuation));
    ensure(ores_native_execution_context_store_live(group.executions) == 0);
    ensure(ores_native_continuation_store_live(group.continuations) == 0);
    group_unlock();

    ensure(pthread_cond_destroy(&frame.completed) == 0);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    fprintf(stderr,
        "SOURCE_AWAIT_DONE_TRACE_PASS terminal_ack=1 execution_id_persisted=1 fresh_resume=1 root_slot=%u source_token=%llu\n",
        SOURCE_GROUP_ROOT_SLOT,
        (unsigned long long)source_token);
#endif

    /*
     * Reclamation is deliberately after the resumed continuation. This keeps
     * the opaque ActorRef allocation valid while the continuation is active,
     * but no guest message/stop capability is admitted after get_done.
     */
    if (id_continuation)
        source_actor_join_claimed(instance, vm, target);
    else
        oreslang_source_actor_join_done(instance);
    return result;
}


int64_t oreslang_source_actor_await_done(
        void* opaque,
        OresSourceActorContinuation continuation,
        uint64_t source_token) {
    return source_actor_await_done_common(
        opaque, 0, continuation, NULL, source_token);
}

int64_t oreslang_source_actor_await_done_id(
        OresSourceActorId identity,
        OresSourceActorIdContinuation continuation,
        uint64_t source_token) {
    return source_actor_await_done_common(
        NULL, identity, NULL, continuation, source_token);
}

int oreslang_source_actor_current_execution_handle(
        OresNativeExecutionHandle* out) {
    if (!out || !ores_native_store_handle_valid(current_source_execution))
        return 0;
    *out = current_source_execution;
    return 1;
}

int oreslang_source_actor_snapshot_current_trace(
        OresNativeExecutionTraceFrame* execution_frames,
        size_t execution_capacity,
        OresNativeContinuationTraceFrame* continuation_frames,
        size_t continuation_capacity,
        OresNativeLogicalTraceResult* out) {
    if (!out || !ores_native_store_handle_valid(current_source_execution)
            || !group.executions || !group.continuations)
        return 0;
    return ores_native_logical_trace_snapshot(
        group.executions,
        group.continuations,
        current_source_execution,
        execution_frames,
        execution_capacity,
        continuation_frames,
        continuation_capacity,
        out);
}

static int request_stop_id_common(OresSourceActorId identity, int allow_failed) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    int accepted = 0;
    if (actor && !atomic_load_explicit(
            &actor->stop_requested, memory_order_acquire)) {
        /* Constructor/READY and STOP order under this SAME group mutex.
         * If the VM declines the stop, do not poison stop_requested. */
        accepted = ores_native_vm_stop_sealed(
            group.vm, ORES_NATIVE_VM_MAIN, actor->ref);
        if (accepted)
            atomic_store_explicit(
                &actor->stop_requested, 1, memory_order_release);
    } else if (actor && allow_failed
               && !atomic_load_explicit(&actor->join_started, memory_order_acquire)
               && atomic_load_explicit(&actor->failure_code, memory_order_acquire)) {
        /* The failing turn already sealed this exact live incarnation.
         * Allow its host to finish the normal request-stop/join sequence. */
        accepted = 1;
    }
    group_unlock();
    return accepted;
}

int oreslang_source_actor_try_request_stop_id(OresSourceActorId identity) {
    return request_stop_id_common(identity, 0);
}

void oreslang_source_actor_request_stop_id(OresSourceActorId identity) {
    const int accepted = request_stop_id_common(identity, 1);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (!accepted)
        fputs("SOURCE_ACTOR_CHECKED_ID_REJECTED\n", stderr);
#endif
    ensure(accepted);
}

void oreslang_source_actor_request_stop(void* opaque) {
    /*
     * Validate live membership BEFORE dereferencing actor fields. Old pointer
     * values cannot be authenticated across allocator reuse; this is only a
     * UAF mitigation for a completely retired, unregistered allocation.
     */
    group_lock();
    SourceActor* instance = live_actor_pointer_locked(opaque);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (!instance)
        fputs("SOURCE_ACTOR_LEGACY_STALE_POINTER_DENIED\n", stderr);
#endif
    ensure(instance && instance->magic == SOURCE_ACTOR_MAGIC);
    int expected = 0;
    const int first_request = atomic_compare_exchange_strong_explicit(
        &instance->stop_requested,
        &expected,
        1,
        memory_order_acq_rel,
        memory_order_acquire);
    /* A frame error may already have sealed the mailbox on the carrier.
     * An outer host may still issue its ordinary stop/get_done sequence. */
    ensure(first_request ||
        atomic_load_explicit(&instance->logical_frame_failed, memory_order_acquire) ||
        atomic_load_explicit(&instance->failure_code, memory_order_acquire));

    const size_t slot = (size_t)instance->ref.actor_slot;
    ensure(group.vm && slot < group.next_slot
        && group.actors[slot] == instance);
    /*
     * Source stop matches Java ActorRef.stop(), not gracefulStop(): reject
     * future DATA and abandon queued DATA, while an already-active turn is
     * allowed to cross its physical execution boundary.
     */
    if (first_request)
        ensure(ores_native_vm_stop_sealed(
            group.vm, ORES_NATIVE_VM_MAIN, instance->ref));
    group_unlock();
}

/* Called ONLY after join_started was exclusively claimed under group
 * mutex. The claimant pins the allocation and VM until this function
 * returns; no other join may free it concurrently. */
static void source_actor_join_claimed(
        SourceActor* instance, OresNativeVM* vm, OresNativeActorRef target) {
    OresNativeExecutionContext carrier = {0};
    for (int domain = 0; domain < ORES_NATIVE_VM_DOMAIN_COUNT; ++domain)
        ensure(!ores_native_vm_current_execution_context(
            vm, (enum OresNativeVMDomain)domain, &carrier));
    const size_t slot = (size_t)target.actor_slot;
    ensure(ores_native_vm_wait_done(
        vm, ORES_NATIVE_VM_MAIN, target));

    group_lock();
    ensure(group.vm == vm && slot < group.next_slot
        && group.actors[slot] == instance && instance->ref.actor_slot == slot);
    /* READY is an admitted logical observer on the root CONTROL lane.
     * A physical DONE acknowledgement is not permission to free memory
     * while that observer may still resume and inspect this actor. */
    while (instance->blocking_ready_waiters != 0 ||
           (group.pending_ready && group.pending_ready->actor == instance) ||
           (group.pending_done && group.pending_done->actor == instance))
        ensure(pthread_cond_wait(&group.observer_drained, &group.mutex) == 0);
    const int startup_state = atomic_load_explicit(
        &instance->startup_state, memory_order_acquire);
    ensure(startup_state == ORES_SOURCE_ACTOR_STARTUP_READY
        || startup_state
            == ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY);
    ensure(ores_native_vm_poll_done(
        group.vm, ORES_NATIVE_VM_MAIN, instance->ref));

    OresNativeActorTerminalState terminal = {0};
    ensure(ores_native_vm_actor_terminal_state(
        group.vm, ORES_NATIVE_VM_MAIN, instance->ref, &terminal));
    ensure(terminal.kind == ORES_NATIVE_TERMINATION_STOPPED);
    ensure(terminal.processed_user_messages
        + terminal.abandoned_user_messages
        == terminal.accepted_user_messages);
    ensure(terminal.processed_user_messages
        == atomic_load_explicit(&instance->processed, memory_order_acquire));
    /* Actor-origin failures still count as physically returned DATA callbacks
     * at the scheduler layer, but NEVER as successful guest messages. */
    const uint64_t successful = atomic_load_explicit(
        &instance->successful, memory_order_acquire);
    const uint64_t failed = atomic_load_explicit(
        &instance->failed, memory_order_acquire);
    const uint64_t failure_code = atomic_load_explicit(
        &instance->failure_code, memory_order_acquire);
    ensure(successful <= terminal.processed_user_messages
        && failed == terminal.processed_user_messages - successful);
    const int constructor_panic = startup_state == ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY
        && atomic_load_explicit(&instance->constructor_started, memory_order_acquire)
        && atomic_load_explicit(&instance->logical_frame_failed, memory_order_acquire)
        && terminal.processed_user_messages == 0
        && failure_code == ORES_SOURCE_ACTOR_FAILURE_PANIC;
    ensure(failure_code == 0 || failed > 0 || constructor_panic);
    ensure(terminal.abandoned_control_messages == 0);

    /*
     * get_done parity requires physical quiescence, not a logical stop bit.
     * Reclaim the actor-owned heap only after the VM terminal acknowledgement.
     */
    ores_actor_i64_heap_retire(instance->heap);
    ensure(ores_actor_i64_heap_try_destroy(instance->heap));
    /* Physical STOP acknowledgement gates both heap and logical-frame free. */
    ensure(!instance->awaiting.data.execution_id);
    ensure(ores_logical_frames_v1_close(instance->logical_frames));

    /* The VM requires a trusted resource-finalization receipt *after* the
     * physical actor DONE and both actor-owned allocations are gone. Only
     * the registered parent can consume this typed failure/STOPPED notice.
     * Once acknowledged, a duplicate is rejected by the VM. */
    ensure(ores_native_vm_confirm_supervised_finalized(
        group.vm, ORES_NATIVE_VM_MAIN, instance->ref));
    OresNativeActorTerminalFailure notice = {
        .kind = failure_code ? ORES_NATIVE_CONTROL_PANIC : ORES_NATIVE_CONTROL_STOPPED,
        .child = instance->ref,
        .failure_code = failure_code,
        .correlation = instance->id
    };
    /* The reserved parent CONTROL slot is bounded. Publication can fail
     * transiently if occupied; do not lose the notice. We are the external
     * host, never a carrier turn. Release group mutex while waiting, because
     * root CONTROL callbacks may need it to finish. No per-retry allocation. */
    group_unlock();
    while (!ores_native_vm_publish_supervised_failure(
            group.vm, ORES_NATIVE_VM_MAIN, notice))
        sched_yield();
    group_lock();
    ensure(group.vm && slot < group.next_slot
        && group.actors[slot] == instance);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    fprintf(stderr,
        "SOURCE_ACTOR_SPAWN_STOP_VERIFIED constructor_on_worker=%d released=1 ready=%d accepted=%llu processed=%llu abandoned=%llu last=%lld successful=%llu failed=%llu failure_code=%llu\n",
        atomic_load_explicit(
            &instance->constructor_started, memory_order_acquire),
        startup_state == ORES_SOURCE_ACTOR_STARTUP_READY,
        (unsigned long long)terminal.accepted_user_messages,
        (unsigned long long)terminal.processed_user_messages,
        (unsigned long long)terminal.abandoned_user_messages,
        (long long)atomic_load_explicit(
            &instance->last_result, memory_order_relaxed),
        (unsigned long long)successful,
        (unsigned long long)failed,
        (unsigned long long)failure_code);
#endif
    /* Physical STOP is acknowledged: no turn can run either image any more.
     * Lease release is a nonblocking counter decrement by contract. */
    if (instance->pending_lease) instance->pending_lease->release(instance->pending_lease);
    if (instance->code_lease) instance->code_lease->release(instance->code_lease);
    instance->pending_lease = NULL;
    instance->code_lease = NULL;
    free(instance->evidence_before);
    free(instance->evidence_after);
    instance->evidence_before = instance->evidence_after = NULL;
    group.actors[slot] = NULL;
    free(instance->protocol);
    instance->magic = 0;
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (test_force_address_reuse) {
        /* Test-only single-entry allocator freelist. The next actor gets
         * the SAME SourceActor address; its globally unique ID differs.
         * A bounded single cache avoids indefinite tombstone allocation. */
        ensure(test_recycled_actor == NULL);
        memset(instance, 0, sizeof(*instance));
        test_recycled_actor = instance;
    } else
#endif
    free(instance);
    ensure(group.live > 0);
    group.live--;

    if (group.live == 0) {
        ensure(group.pending_ready == NULL && group.pending_done == NULL);
        ensure(ores_native_execution_context_store_live(group.executions) == 0);
        ensure(ores_native_continuation_store_live(group.continuations) == 0);

        close_group_storage_locked();
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
        fprintf(stderr,
            "SOURCE_ACTOR_GROUP_VERIFIED active=0 slots=%zu peak=%zu carriers=%u\n",
            group.next_slot, group.peak, SOURCE_GROUP_CARRIERS);
#endif
        group.next_slot = 0;
        group.peak = 0;
    }
    group_unlock();
}


static SourceActor* live_actor_pointer_locked(void* opaque) {
    if (!opaque || !group.vm) return NULL;
    for (size_t slot = 0; slot < group.next_slot; ++slot)
        if (group.actors[slot] == opaque)
            return group.actors[slot];
    return NULL;
}

static void claim_actor_join_locked(SourceActor* actor) {
    ensure(actor != NULL && actor->magic == SOURCE_ACTOR_MAGIC);
    ensure(atomic_load_explicit(
        &actor->stop_requested, memory_order_acquire) == 1);
    int expected = 0;
    ensure(atomic_compare_exchange_strong_explicit(
        &actor->join_started, &expected, 1,
        memory_order_acq_rel, memory_order_acquire));
}

void oreslang_source_actor_join_done_id(OresSourceActorId identity) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (!actor)
        fputs("SOURCE_ACTOR_CHECKED_ID_REJECTED\n", stderr);
#endif
    claim_actor_join_locked(actor);
    OresNativeVM* vm = group.vm;
    const OresNativeActorRef target = actor->ref;
    group_unlock();
    source_actor_join_claimed(actor, vm, target);
}

void oreslang_source_actor_stop_id(OresSourceActorId identity) {
    oreslang_source_actor_request_stop_id(identity);
    oreslang_source_actor_join_done_id(identity);
}

void oreslang_source_actor_graceful_stop_id(OresSourceActorId identity) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    ensure(actor && actor->magic == SOURCE_ACTOR_MAGIC && !actor->task_resume && !actor->protocol);
    OresNativeExecutionContext carrier = {0};
    for (int domain = 0; domain < ORES_NATIVE_VM_DOMAIN_COUNT; ++domain)
        ensure(!ores_native_vm_current_execution_context(group.vm, (enum OresNativeVMDomain)domain, &carrier));
    ensure(atomic_load_explicit(&actor->startup_state, memory_order_acquire) == ORES_SOURCE_ACTOR_STARTUP_READY);
    if (!atomic_load_explicit(&actor->stop_requested, memory_order_acquire)) {
        // Scheduler seals new sends while retaining queued synchronous DATA.
        ensure(ores_native_vm_stop(group.vm, ORES_NATIVE_VM_MAIN, actor->ref));
        atomic_store_explicit(&actor->stop_requested, 1, memory_order_release);
    } else {
        // A prior actor-origin panic already sealed this incarnation. Join
        // the failure rather than fabricate a successful graceful request.
        ensure(atomic_load_explicit(&actor->failure_code, memory_order_acquire));
    }
    claim_actor_join_locked(actor);
    OresNativeVM* vm = group.vm;
    const OresNativeActorRef target = actor->ref;
    group_unlock();
    source_actor_join_claimed(actor, vm, target);
}

/* Compatibility ABI: pointer membership avoids some stale dereferences,
 * but recycled malloc addresses are still ambiguous. Compiler-generated
 * new source must use the identity API, not this legacy path. */
void oreslang_source_actor_join_done(void* opaque) {
    group_lock();
    SourceActor* actor = live_actor_pointer_locked(opaque);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    if (!actor)
        fputs("SOURCE_ACTOR_LEGACY_STALE_POINTER_DENIED\n", stderr);
#endif
    claim_actor_join_locked(actor);
    OresNativeVM* vm = group.vm;
    const OresNativeActorRef target = actor->ref;
    group_unlock();
    source_actor_join_claimed(actor, vm, target);
}

void oreslang_source_actor_stop(void* opaque) {
    /*
     * Preserve synchronous stop for source paths that do not await get_done.
     * get_done lowering instead emits request_stop followed by await_done.
     */
    oreslang_source_actor_request_stop(opaque);
    oreslang_source_actor_join_done(opaque);
}

int atto_source_actor_migration_evidence_v1(
        OresSourceActorId identity, int64_t* before, int64_t* after,
        uint64_t capacity, uint64_t* out_count, int* out_after_valid) {
    if (!out_count || !out_after_valid) return 0;
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    int ok = actor && actor->evidence_before && actor->evidence_count <= capacity;
    if (ok) {
        *out_count = actor->evidence_count;
        *out_after_valid = actor->evidence_after_valid;
        if (before) memcpy(before, actor->evidence_before, actor->evidence_count * sizeof(int64_t));
        if (after && actor->evidence_after_valid)
            memcpy(after, actor->evidence_after, actor->evidence_count * sizeof(int64_t));
    }
    group_unlock();
    return ok;
}
