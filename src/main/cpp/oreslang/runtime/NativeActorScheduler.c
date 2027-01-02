#if defined(__linux__) && !defined(_GNU_SOURCE)
/* cpu_set_t, pthread_attr_setaffinity_np and sched_getcpu. */
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
/* pthread_cond_timedwait_relative_np for the timer keeper park. */
#define _DARWIN_C_SOURCE
#endif
#include "oreslang/runtime/NativeActorScheduler.h"
#include "oreslang/runtime/NativeCallerIdentity.h"
#include "oreslang/runtime/NativePeriodicRelease.h"
#include "oreslang/runtime/NativeExecutionAuthority.h"
#include "oreslang/runtime/NativeExecutionContext.h"
#include "oreslang/runtime/NativePhysicalTurnGate.h"
#include "oreslang/runtime/OresStdSyncAdmission.h"
#include "oreslang/runtime/AttoScheduleControlV1.h"
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
#include <stdio.h>
#endif
/* Private static copy of the timer wheel: no extra translation unit. */
#define ORES_TW_NO_PROTOTYPES
#define ORES_TW_API static inline
#include "oreslang/runtime/NativeTimerWheelImpl.inc"
#undef ORES_TW_API
#include <pthread.h>
#include <errno.h> /* ENOTSUP for the musl affinity fallback */
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <limits.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#define ORES_SCHED_IO_EPOLL 1
#elif defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/event.h>
#define ORES_SCHED_IO_KQUEUE 1
#endif
#include <unistd.h>
#include <errno.h>
#ifdef ORESLANG_NATIVE_TEST_PTHREAD_CREATE_FAILURE
/* Only compiled in the isolated fault-injection CTest; absent in production. */
static _Atomic int fail_next_carrier_create;
void ores_native_actor_scheduler_test_fail_next_create(void) {
    atomic_store_explicit(&fail_next_carrier_create, 1, memory_order_relaxed);
}
#endif
static int create_carrier(pthread_t* tid, void* context);
struct OresNativeActorScheduler;
static size_t poll_timers_locked(struct OresNativeActorScheduler* s);
static uint64_t timer_now_locked(const struct OresNativeActorScheduler* s);
static void timer_keeper_wait_locked(struct OresNativeActorScheduler* s, uint64_t wait_ns);
static void keeper_signal_locked(struct OresNativeActorScheduler* s);
static size_t poll_io_nonblocking_locked(struct OresNativeActorScheduler* s, uint64_t* polls);
static void io_keeper_park_locked(struct OresNativeActorScheduler* s, uint64_t wait_ns);
static void io_release_watch_locked(struct OresNativeActorScheduler* s, uint32_t watch1);

typedef enum {
    WAKE_EMPTY = 0, WAKE_RESERVED = 1, WAKE_TRANSFERRED = 2,
    WAKE_READY = 3, WAKE_EXECUTING = 4
} WakeState;
typedef struct WakeCredit WakeCredit;
typedef struct {
    ores_std_ticket permit;
    WakeCredit* wake;
    size_t actor;
    uint64_t execution;
} CriticalAdmission;
typedef struct {
    /* The scheduler lifecycle lock serializes the std gate, its ticket
     * mapping and wake publication. No gate lock spans a guest callback. */
    ores_std_sync_gate gate;
    CriticalAdmission admissions[ORES_STD_SYNC_CAPACITY];
} SchedulerCritical;
typedef struct {
    WakeCredit* head;
    WakeCredit* tail;
    uint32_t count;
} ChannelWaitQueue;
typedef struct {
    ChannelWaitQueue readers;
    ChannelWaitQueue writers;
    int64_t* buffer;
    uint32_t head, buffered;
    int closed;
    int close_pending;
} SchedulerChannel;
typedef struct {
    OresNativeActorRef parent, child;
    WakeCredit* waiter;
    int64_t value;
    uint32_t closed_channel1;
    unsigned returned, observed, delivered;
} SchedulerScalarJoin;
struct WakeCredit {
    OresNativeWakeTicket ticket;
    OresNativeWakeOutcome outcome;
    WakeState state;
    uint32_t critical_slot1;
    uint64_t generation; /* never recycled at UINT64_MAX */
    /* Runtime-authenticated source DATA-mail at WAKE reservation, 0 for
     * outside-DATA and generic callback reservations. Never guest supplied. */
    uint64_t originating_data_mail;
    /* Scheduler timer wheel handle while a monotonic deadline owns this
     * TRANSFERRED wake (contracts/v1/TIMER_ENGINE_V1.md), else 0. */
    uint64_t timer;
    uint64_t periodic_epoch, periodic_period, periodic_last, periodic_deadline;
    unsigned periodic_timer_won;
    /* I/O readiness watch (index + 1) owning this TRANSFERRED wake, else 0,
     * and the readiness mask delivered with its READY publication. */
    uint32_t io_watch;
    uint32_t io_revents;
    ChannelWaitQueue* channel_queue;
    WakeCredit* channel_prev;
    WakeCredit* channel_next;
    unsigned closed_join_dependency;
    int64_t channel_value;
    OresNativeChannelWakeResult channel_result;
    OresNativeSuspensionReason reason;
    uint64_t published_ns, claimed_ns;
    unsigned published_clock_valid, claimed_clock_valid;
    OresNativeDataReleaseObservation data_release;
    unsigned data_release_valid;
    uint64_t originating_dispatch;
    OresNativeReleaseSource release_source;
};
static WakeCredit* matching_wake_locked(OresNativeActorScheduler* s, OresNativeWakeTicket t);
/* Preallocated DATA receipt escrow; separate from WAKE and supervisor CONTROL.
 * The caller's logical guest turn may outlive its native DATA callback. */
typedef enum { RETAINED_EMPTY=0, RETAINED_IN_CALLBACK=1, RETAINED_PENDING=2
} RetainedDataState;
typedef struct {
    uint64_t generation;
    uint64_t execution_id;
    RetainedDataState state;
    unsigned cleanup_reserved;
} RetainedDataCredit;
/* Turn classes double as dispatch kinds and ready-queue indexes. */
enum { TURN_DATA, TURN_TASK, TURN_WAKE, TURN_CONTROL, TURN_CLEANUP,
       TURN_COOPERATE, TURN_CLASSES };
typedef struct {
    uint64_t* messages; /* fixed ring, assigned at scheduler startup */
    uint64_t* mail_sequences; /* monotonic admission ordinal per ring entry */
    size_t head, tail, queued;
    uint64_t* tasks; /* actor-owned continuation handles, never user DATA */
    size_t task_head, task_tail, task_queued;
    uint64_t cooperate_handle; /* one runnable handoff from this actor's lease */
    uint32_t critical_slot1; /* optional scope-owned lock admission */
    uint32_t closing_channel1; /* deferred channel ID plus one */
    unsigned active;
    pthread_t carrier_owner; /* owning physical worker while active */
    unsigned carrier_owner_valid;
    unsigned has_control;
    /* One preallocated supervisor failure receipt per child incarnation. */
    OresNativeActorRef supervisor;
    unsigned supervisor_bound;
    unsigned failure_state; /* 0 unused, 1 queued, 2 executing, 3 acknowledged */
    uint32_t failure_next;
    uint32_t failure_head, failure_tail; /* intrusive per-parent FIFO */
    WakeCredit* wakes; /* preallocated producer-local escrow credits */
    size_t wake_live, wake_ready, wake_cursor;
    RetainedDataCredit* retained; /* preallocated DATA receipts */
    size_t retained_live;
    size_t receive_limit;
    int drain_receives; /* starts no DATA while a receive is retained */
    unsigned retained_in_callback; /* active DATA already counted in retained_live */
    size_t cleanup_reserved;
    unsigned cleanup_ready, cleanup_running, cleanup_failed;
    OresNativeRetainedDataTicket cleanup_ticket;
    uint64_t control_payload;
    OresNativeActorTerminalFailure failure;
    unsigned control_is_failure;
    unsigned spawned, retired, panic_fenced;
    OresNativeActorHealth data_health; /* mutable only under the scheduler lock */
#ifdef ORES_NATIVE_COVERAGE_LIFECYCLE_V1
    uint32_t coverage_token;
#endif
    uint64_t generation;
    uint64_t resource_loans; /* exact-incarnation external physical resources */
    size_t done_waiters; /* observers pinned across cond_wait */
    uint64_t accepted_user_messages;
    uint64_t processed_user_messages;
    uint64_t abandoned_user_messages;
    OresNativeActorTerminationKind requested_terminal_kind;
    unsigned terminal_valid;
    OresNativeActorTerminalState terminal;
    /* Stable actor-lifetime allocation capability, independent of turn ids. */
    OresNativeAllocationDomainRef allocation_domain;
    OresNativeExecutionAuthority authority;
    /* Intrusive ready-queue links, one per turn class (see TURN_*). A lane is
     * linked exactly when it is idle and has work in the class. Selection
     * reads queue heads or a bounded locality window instead of scanning lanes. */
    uint32_t rq_next[TURN_CLASSES], rq_prev[TURN_CLASSES];
    unsigned char rq_in[TURN_CLASSES];
    /* Carrier slot that ran this lane's last turn, plus one (0 = none). A
     * soft placement hint only: it never grants the carrier any authority. */
    uint32_t last_carrier1;
} ActorLane;

/* Only after validating the ref under the scheduler lock. Cleanup and
 * release operations intentionally remain available after a panic. */
static int lane_accepts_work(const ActorLane* lane) {
    return !lane->retired && !lane->panic_fenced;
}
static void activate_retained_cleanup_locked(OresNativeActorScheduler*, size_t);
#define RQ_NIL UINT32_MAX
enum { MAX_CARRIERS = 128, MAX_IDLE_SPIN_NS = 1000000 };
typedef enum {
    CARRIER_THREADS = 0, CARRIER_CALLER_READY, CARRIER_CALLER_RUNNING, CARRIER_CALLER_RETURNED
} CarrierDriverState;
typedef struct {
    uint32_t head, tail;
} ReadyQueue;
typedef struct {
    OresNativeActorScheduler* scheduler;
    size_t index;
    ReadyQueue queues[TURN_CLASSES]; /* stable homes in work-stealing mode */
    unsigned char local_claims[TURN_CLASSES];
    size_t next_victim[TURN_CLASSES];
    /* Set by the carrier itself after reading back its OS affinity. */
    int affinity_observed;
    OresNativeCarrierObservation observation;
} CarrierSlot;
struct OresNativeActorScheduler {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    pthread_cond_t drained;
    ActorLane* actors;
    SchedulerCritical* critical;
    SchedulerScalarJoin scalar_join; /* optional, bound before dispatch */
    uint64_t* slots;
    uint64_t* sequence_slots;
    uint64_t* task_slots;
    WakeCredit* wake_slots;
    RetainedDataCredit* retained_slots;
    pthread_t* threads;
    CarrierSlot* carrier_slots;
    size_t actor_count, per_actor_capacity, worker_count, started_workers;
    size_t wake_credits_per_actor, task_capacity_per_actor;
    CarrierDriverState caller_state; /* protected by the scheduler lock */
    uint64_t caller_identity;      /* nonrecycling thread-lifetime identity */
    size_t outstanding, runnable_lanes;
    ReadyQueue queues[TURN_CLASSES];
    size_t ready_counts[TURN_CLASSES];
    int prefer_cooperate; /* DATA gets the first contested turn */
    /* Turns of a higher class that ran while new tasks or DATA were ready. */
    unsigned passed_over[2];
    /* Carrier affinity (CONTINUATION_LOCALITY_V1 rule 5): a carrier picks a
     * lane it ran last from the first affinity_window entries of a WAKE,
     * TASK or DATA queue. head_skips bounds how often a queue head can be
     * passed over, so affinity never starves FIFO order. */
    OresNativeQueuePolicy queue_policy; /* calloc initializes legacy AUTO */
    uint32_t affinity_window;
    unsigned char head_skips[TURN_CLASSES];
    uint64_t affine_picks;
    uint64_t stolen_turns;
    /* Measured on accepted physical turns under the scheduler lock. These
     * count actor-carrier switches, NOT hardware cache misses or ownership
     * transfers. No allocation, syscall, or extra hot-path atomic. */
    uint64_t carrier_migrations;
    uint64_t continuation_migrations; /* WAKE, TASK or COOPERATE */
    /* Carriers parked in pthread_cond_wait(ready) / busy-polling work_epoch.
     * Both change only under `lock`, which is what makes skipping a signal
     * safe: a producer that sees a spinner knows it will re-check under the
     * lock before it can park. */
    size_t idle_waiters, spinners;
    /* Wakes owed to parked carriers. Raised under `lock` and sent by unlock(),
     * so a woken carrier does not immediately block on the lock its waker
     * still holds. Always sent before this thread waits or leaves. */
    size_t deferred_ready_signals;
    /* A parked carrier was signaled to watch timers and I/O and has not run yet. */
    int keeper_called;
    size_t carriers_checked_in; /* carriers that reached their run loop */
    int observe_carriers;
    size_t observed_running, observed_peak_running;
    /* Bumped (under lock) whenever new work or a lifecycle change may need a
     * carrier. Spinning carriers read it without the lock. */
    _Atomic uint64_t work_epoch;
    uint32_t idle_spin_ns; /* bootstrap-only; 0 = park immediately */
    int cpu_affinity_configured;
    size_t cpu_count;
    uint32_t cpus[MAX_CARRIERS];
    uint64_t domain;
    uint64_t next_execution;
    uint64_t reserved_executions;
    uint64_t reserved_wakes; /* future accepted/execution credits */
    uint64_t reserved_cleanup_acceptances; /* STOP cleanup acceptance slots */
    uint64_t resource_loans; /* external resources across all actor lanes */
    uint64_t accepted, rejected, completed, abandoned_data, control_completed, wakes_completed;
    int retired;
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    int schedule_controlled;
    uint64_t control_deadline; /* 0 is none */
    void (*control_expire)(void*);
    void* control_context;
#endif
    int priority_inheritance_enabled;
#ifdef ORES_NATIVE_COVERAGE_LIFECYCLE_V1
    OresCoverageLifecycleV1 coverage;
    unsigned coverage_ever_spawned;
#endif
    int explicit_carrier_policy;
    int carrier_policy;
    int carrier_priority;
    OresNativeActorTaskFn callback;
    OresNativeActorTaskFn control_callback;
    OresNativeActorPanicFn panic_callback;
    OresNativeActorWakeFn wake_callback;
    OresNativeActorRetainedCleanupFn cleanup_callback;
    OresNativeActorTaskFn task_callback;
    OresNativeActorTaskFn task_cancel_callback;
    void* context;
    OresNativePhysicalTurnGate* physical_turn_gate;
    /* TIMERS phase of the carrier loop. Bootstrap-configured, lock-guarded.
     * At most one idle carrier (the keeper) waits on timer_cv with a timeout
     * equal to the next deadline; every dispatch iteration also polls due
     * timers so expiry is not starved while all carriers are busy. */
    OresTimerWheel* timer_wheel;
    int timer_wheel_owned;
    pthread_cond_t timer_cv;
    uint64_t timer_origin;
    uint64_t timer_next;        /* cached lower bound on the next deadline */
    uint64_t timer_wait_until;  /* keeper's current timeout, UINT64_MAX if none */
    int timer_keeper_waiting;   /* the keeper (timers and/or I/O) is parked */
    uint64_t timers_fired, timers_cancelled;
    /* I/O PARK (contracts/v1/CONTROL_LOOP_V1.md): carrier-integrated
     * readiness. The keeper blocks in epoll/kqueue with the next timer
     * deadline as timeout; when no keeper owns the poller, busy carriers
     * poll nonblocking at a bounded rate under the scheduler lock.
     * Preallocated watch table; tokens are (generation << 32) | (index + 1). */
    int io_enabled;
    int io_poll_fd;
    int io_wake_fd;               /* Linux eventfd; unused on kqueue */
    uint32_t io_capacity;
    uint32_t io_armed;
    int32_t io_free;
    int32_t* io_next;
    int* io_fd;
    /* Bit per descriptor with a live watch. Grows with the largest one. */
    int io_polling; /* a carrier polls without the lock */
    uint64_t* io_watched;
    size_t io_watched_words;
    uint32_t* io_generation;
    uint32_t* io_events;          /* requested ORES_NATIVE_IO_* interest */
    uint32_t* io_owner_slot;      /* producer actor slot */
    uint32_t* io_owner_credit;    /* producer wake credit */
    uint64_t io_last_poll;
    uint64_t io_delivered, io_cancelled;
    SchedulerChannel* channels;
    int64_t* channel_storage;
    uint32_t channel_count, channel_capacity;
};
/* Account for retained DATA without charging its active carrier twice. */
static size_t actor_data_occupancy(const ActorLane* lane) {
    return lane->queued + lane->retained_live
        + (size_t)(lane->active && !lane->retained_in_callback);
}
/* Keep future WAKE and prepaid STOP cleanup acceptance credits separate. */
static int accepted_capacity_available(const OresNativeActorScheduler* s) {
    return s->reserved_cleanup_acceptances <= UINT64_MAX - s->reserved_wakes
        && s->accepted < UINT64_MAX - s->reserved_wakes
                          - s->reserved_cleanup_acceptances;
}
static _Thread_local OresNativeActorScheduler* executing;
static _Thread_local int running_caller_driver;
static _Thread_local int executing_retained_valid;
static _Thread_local OresNativeRetainedDataTicket executing_retained_ticket;
static _Thread_local int executing_kind = -1;
static _Thread_local int executing_guest_task;
static _Thread_local OresNativeActorRef executing_actor;
static _Thread_local OresExecutionClaim executing_claim;
static _Thread_local uint64_t executing_data_mail_sequence;
static _Thread_local OresNativeExecutionContext executing_context;
static _Thread_local OresNativeWakeTicket executing_wake;
static _Thread_local OresNativeWakeOutcome executing_wake_outcome;
static _Thread_local int executing_wake_valid;
static _Thread_local OresNativeWakeTicket executing_suspend_ticket;
static _Thread_local int executing_suspend_valid;
/* Only live guest DATA/TASK or READY WAKE can nominate a new wait. */
static OresNativeReleaseSource current_release_source(void) {
    if (executing_kind == TURN_DATA) return ORES_NATIVE_RELEASE_SOURCE_DATA;
    if (executing_kind == TURN_TASK) return ORES_NATIVE_RELEASE_SOURCE_TASK;
    if (executing_kind == TURN_WAKE && executing_wake_valid
            && executing_wake_outcome == ORES_NATIVE_WAKE_READY)
        return ORES_NATIVE_RELEASE_SOURCE_WAKE;
    return 0;
}
static _Thread_local int carrier_identity;
static _Atomic(uint64_t) next_scheduler_domain = 1;

/* Never wrap a scheduler-domain capability back to 1: a stale ActorRef
 * must not match a new scheduler even after counter exhaustion. The
 * UINT64_MAX value is permanently reserved as the exhausted sentinel.
 * A CAS loop also preserves uniqueness under concurrent scheduler opens. */
static uint64_t allocate_scheduler_domain(void) {
    uint64_t candidate = atomic_load_explicit(
        &next_scheduler_domain, memory_order_relaxed);
    while (candidate != 0 && candidate != UINT64_MAX) {
        if (atomic_compare_exchange_weak_explicit(
                &next_scheduler_domain, &candidate, candidate + 1,
                memory_order_relaxed, memory_order_relaxed))
            return candidate;
    }
    return 0;
}
#ifdef ORESLANG_NATIVE_TEST_DOMAIN_EXHAUSTION
/* Only compiled in the isolated security test binary, never production. */
void ores_native_actor_scheduler_test_set_next_domain(uint64_t value) {
    atomic_store_explicit(&next_scheduler_domain, value, memory_order_relaxed);
}
#endif

static int init_scheduler_mutex(OresNativeActorScheduler* s,
        OresNativeSchedulerLockProtocol protocol) {
    pthread_mutexattr_t attr;
    int attr_ready = pthread_mutexattr_init(&attr) == 0;
    if (attr_ready && protocol == ORES_NATIVE_SCHEDULER_LOCK_THROUGHPUT) {
        /* Explicitly no PI: a contended PI mutex always enters the kernel. */
#if defined(__GLIBC__) && defined(PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP)
        (void)pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ADAPTIVE_NP);
#endif
        s->priority_inheritance_enabled = 0;
        const int ok = pthread_mutex_init(&s->lock, &attr) == 0;
        if (pthread_mutexattr_destroy(&attr) != 0) abort();
        return ok;
    }
    if (attr_ready) {
#if defined(_POSIX_THREAD_PRIO_INHERIT) && _POSIX_THREAD_PRIO_INHERIT >= 0
        if (pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) == 0
                && pthread_mutex_init(&s->lock, &attr) == 0) {
            s->priority_inheritance_enabled = 1;
            if (pthread_mutexattr_destroy(&attr) != 0) abort();
            return 1;
        }
#endif
        if (pthread_mutexattr_destroy(&attr) != 0) abort();
    }
    /* General-purpose execution remains portable when PI is unavailable.
     * Hard-RT admission must separately require the query below to be true. */
    s->priority_inheritance_enabled = 0;
    return pthread_mutex_init(&s->lock, NULL) == 0;
}
static void lock(OresNativeActorScheduler* s) {
    if (pthread_mutex_lock(&s->lock) != 0) abort();
}
static void unlock(OresNativeActorScheduler* s) {
    /* Destruction joins every carrier and requires producers to be fenced, so
     * `ready` outlives a signal sent from inside this call. */
    size_t signals = s->deferred_ready_signals;
    s->deferred_ready_signals = 0;
    if (pthread_mutex_unlock(&s->lock) != 0) abort();
    while (signals--)
        if (pthread_cond_signal(&s->ready) != 0) abort();
}
/* A condition wait releases the lock without passing through unlock(). */
static void flush_ready_signals_locked(OresNativeActorScheduler* s) {
    while (s->deferred_ready_signals) {
        --s->deferred_ready_signals;
        if (pthread_cond_signal(&s->ready) != 0) abort();
    }
}

static int wait_drained_locked(OresNativeActorScheduler* s) {
    flush_ready_signals_locked(s);
    return pthread_cond_wait(&s->drained, &s->lock);
}

static void close_channel_locked(OresNativeActorScheduler* s, SchedulerChannel* channel);
static void cancel_critical_locked(OresNativeActorScheduler* s, size_t actor);
static void release_critical_locked(OresNativeActorScheduler* s, size_t actor);
static void publish_scalar_join_locked(OresNativeActorScheduler* s, const ActorLane* child);
static void publish_terminal_locked(
        OresNativeActorScheduler* s, size_t actor_index) {
    ActorLane* lane = &s->actors[actor_index];
    if (!lane->spawned || lane->terminal_valid
            || !lane->retired || lane->active || lane->queued || lane->has_control
            || lane->failure_state == 1 || lane->failure_state == 2
            || lane->wake_live || lane->wake_ready || lane->task_queued || lane->cooperate_handle
            || lane->retained_live || lane->cleanup_failed || lane->resource_loans)
        return;
    if (ores_execution_phase(&lane->authority) != ORES_EXEC_TERMINATED)
        return;
    if (lane->requested_terminal_kind != ORES_NATIVE_TERMINATION_STOPPED
            && lane->requested_terminal_kind != ORES_NATIVE_TERMINATION_RUNTIME_RETIRED)
        abort();
    if (lane->processed_user_messages > lane->accepted_user_messages)
        abort();
    if (lane->abandoned_user_messages
            > lane->accepted_user_messages - lane->processed_user_messages)
        abort();
    if (lane->processed_user_messages + lane->abandoned_user_messages
            != lane->accepted_user_messages)
        abort();
    lane->terminal = (OresNativeActorTerminalState){
        .actor = {s->domain, (uint64_t)actor_index, lane->generation},
        .kind = lane->requested_terminal_kind,
        .accepted_user_messages = lane->accepted_user_messages,
        .processed_user_messages = lane->processed_user_messages,
        .abandoned_user_messages = lane->abandoned_user_messages,
        .abandoned_control_messages = 0,
    };
    lane->terminal_valid = 1;
#ifdef ORES_NATIVE_COVERAGE_LIFECYCLE_V1
    if (s->coverage.entries) {
        /* This is the existing lock-protected quiescent terminal boundary.
         * Retain the incarnation receipt before lane reclamation can erase it. */
        (void)ores_coverage_receipt_v1(&s->coverage, lane->coverage_token,
            s->domain, (uint64_t)actor_index, lane->generation,
            lane->accepted_user_messages, lane->processed_user_messages,
            lane->abandoned_user_messages);
    }
#endif
    if (s->scalar_join.child.scheduler_domain && s->scalar_join.child.actor_slot == actor_index)
        publish_scalar_join_locked(s, lane);
}
#ifdef ORESLANG_NATIVE_TEST_EXECUTION_EXHAUSTION
int ores_native_actor_scheduler_test_set_next_execution(
        OresNativeActorScheduler* s, uint64_t next_execution) {
    if (!s || !next_execution) return 0;
    lock(s);
    const int ok = !s->retired && s->outstanding == 0
        && s->reserved_executions == 0 && s->reserved_wakes == 0;
    if (ok) s->next_execution = next_execution;
    unlock(s);
    return ok;
}
#endif
static int lane_has_work(const ActorLane* lane) {
    return lane->queued || lane->task_queued || lane->cooperate_handle
        || lane->has_control || lane->wake_ready
        || lane->failure_head != RQ_NIL || lane->cleanup_ready;
}
static int lane_may_start_data(const ActorLane* lane) {
    return lane->queued != 0 && (lane->drain_receives ? lane->retained_live == 0
        : lane->retained_live < lane->receive_limit);
}
static int lane_wants_class(const ActorLane* lane, int k) {
    if (lane->active) return 0;
    return k == TURN_CONTROL ? (lane->has_control != 0 || lane->failure_head != RQ_NIL)
         : k == TURN_WAKE ? lane->wake_ready != 0
         : k == TURN_TASK ? lane->task_queued != 0
         : k == TURN_COOPERATE ? lane->cooperate_handle != 0
         : k == TURN_CLEANUP ? lane->cleanup_ready != 0
         : lane_may_start_data(lane);
}
static int sharded_ready_class(const OresNativeActorScheduler* s, int k) {
    return s->queue_policy == ORES_NATIVE_QUEUE_WORK_STEALING
        && k != TURN_CONTROL && k != TURN_CLEANUP;
}
static ReadyQueue* actor_ready_queue(OresNativeActorScheduler* s, size_t i, int k) {
    return sharded_ready_class(s, k)
        ? &s->carrier_slots[i % s->worker_count].queues[k] : &s->queues[k];
}
static void rq_push_locked(OresNativeActorScheduler* s, size_t i, int k) {
    ActorLane* lane = &s->actors[i];
    ReadyQueue* queue = actor_ready_queue(s, i, k);
    if (lane->rq_in[k]) abort();
    lane->rq_next[k] = RQ_NIL;
    lane->rq_prev[k] = queue->tail;
    if (queue->tail == RQ_NIL) queue->head = (uint32_t)i;
    else s->actors[queue->tail].rq_next[k] = (uint32_t)i;
    queue->tail = (uint32_t)i;
    lane->rq_in[k] = 1;
    ++s->ready_counts[k];
}
static void rq_remove_locked(OresNativeActorScheduler* s, size_t i, int k) {
    ActorLane* lane = &s->actors[i];
    ReadyQueue* queue = actor_ready_queue(s, i, k);
    if (!lane->rq_in[k]) abort();
    if (lane->rq_prev[k] == RQ_NIL) queue->head = lane->rq_next[k];
    else s->actors[lane->rq_prev[k]].rq_next[k] = lane->rq_next[k];
    if (lane->rq_next[k] == RQ_NIL) queue->tail = lane->rq_prev[k];
    else s->actors[lane->rq_next[k]].rq_prev[k] = lane->rq_prev[k];
    lane->rq_next[k] = lane->rq_prev[k] = RQ_NIL;
    lane->rq_in[k] = 0;
    --s->ready_counts[k];
}
/* Re-derive lane i's ready-queue membership from its state. Call after any
 * change to active/queued/has_control/wake_ready. Returns 1 when the lane
 * became newly runnable in some class (a carrier may need waking). Newly
 * runnable lanes join at the tail, which gives round-robin fairness. */
static int rq_sync_locked(OresNativeActorScheduler* s, size_t i) {
    ActorLane* lane = &s->actors[i];
    int added = 0;
    for (int k = 0; k < TURN_CLASSES; ++k) {
        const int want = lane_wants_class(lane, k);
        if (want && !lane->rq_in[k]) {
            rq_push_locked(s, i, k);
            added = 1;
        } else if (!want && lane->rq_in[k]) {
            rq_remove_locked(s, i, k);
        }
    }
    return added;
}
static int rq_any_locked(const OresNativeActorScheduler* s) {
    for (int k = 0; k < TURN_CLASSES; ++k)
        if (s->ready_counts[k]) return 1;
    return 0;
}
#ifdef ORESLANG_NATIVE_SCHED_VALIDATE
/* Test-only O(N) cross-check that every queue matches lane state exactly. */
static void rq_validate_locked(OresNativeActorScheduler* s) {
    for (int k = 0; k < TURN_CLASSES; ++k) {
        size_t linked = 0;
        const int sharded = sharded_ready_class(s, k);
        for (size_t home = 0; home < (sharded ? s->worker_count : 1); ++home) {
            ReadyQueue* queue = sharded ? &s->carrier_slots[home].queues[k] : &s->queues[k];
            uint32_t prev = RQ_NIL;
            for (uint32_t i = queue->head; i != RQ_NIL; i = s->actors[i].rq_next[k]) {
                if (i >= s->actor_count || !s->actors[i].rq_in[k]
                        || s->actors[i].rq_prev[k] != prev
                        || actor_ready_queue(s, i, k) != queue
                        || ++linked > s->actor_count)
                    abort();
                prev = i;
            }
            if (queue->tail != prev) abort();
        }
        size_t wanted = 0;
        for (size_t i = 0; i < s->actor_count; ++i) {
            const ActorLane* lane = &s->actors[i];
            if (!!lane->active != !!lane->carrier_owner_valid) abort();
            if (lane_wants_class(lane, k) != lane->rq_in[k]) abort();
            wanted += lane->rq_in[k];
        }
        if (wanted != linked || s->ready_counts[k] != linked) abort();
    }
}
#define RQ_VALIDATE(s) rq_validate_locked(s)
#else
#define RQ_VALIDATE(s) ((void)0)
#endif
/* Signal at most one parked carrier for new runnable work. A spinning
 * carrier sees the epoch bump and takes the work without a kernel wake. */
static void wake_one_locked(OresNativeActorScheduler* s) {
    atomic_fetch_add_explicit(&s->work_epoch, 1, memory_order_release);
    if (s->spinners != 0) return;
    if (s->idle_waiters > 0) {
        if (s->deferred_ready_signals < s->idle_waiters) ++s->deferred_ready_signals;
    } else if (s->timer_keeper_waiting) {
        /* The only idle carrier is the keeper: hand it the work. */
        keeper_signal_locked(s);
    }
}
/* Something has to be watched and no carrier does: call one that is parked. The
 * signal follows the critical section, and one call at a time is enough: whoever
 * wakes becomes the keeper, or takes work and then calls the next one. */
static void call_keeper_locked(OresNativeActorScheduler* s) {
    if (s->timer_keeper_waiting || s->keeper_called || s->spinners || !s->idle_waiters) return;
    s->keeper_called = 1;
    if (s->deferred_ready_signals < s->idle_waiters) ++s->deferred_ready_signals;
}
/* Lifecycle/gate changes every carrier must observe. */
static void wake_all_locked(OresNativeActorScheduler* s) {
    atomic_fetch_add_explicit(&s->work_epoch, 1, memory_order_release);
    if (pthread_cond_broadcast(&s->ready) != 0) abort();
    if (s->timer_wheel && pthread_cond_broadcast(&s->timer_cv) != 0) abort();
    if (s->io_enabled && s->timer_keeper_waiting) keeper_signal_locked(s);
}
/* O(1): supervisor CONTROL outranks WAKE which outranks DATA. A carrier gets
 * two consecutive DATA turns on its most recent actor (warm cache) before
 * the head of the DATA queue gets priority. */
enum { AFFINITY_WINDOW_DEFAULT = 8, AFFINITY_WINDOW_MAX = 64, AFFINITY_MAX_HEAD_SKIPS = 4 };
/* Pick from class k: the first lane in the window that this carrier ran last,
 * else the head. The head may be passed over at most AFFINITY_MAX_HEAD_SKIPS
 * consecutive times, then it is taken regardless (bounded FIFO deviation).
 * Never leaves a runnable turn waiting for a particular carrier. */
static size_t pick_affine_locked(OresNativeActorScheduler* s, int k, size_t self) {
    const uint32_t head = s->queues[k].head;
    /* With only one started carrier, scanning actor queue nodes cannot
     * improve locality and only pollutes L1/L2. Keep FIFO until a second
     * physical worker has actually started. */
    if (s->queue_policy == ORES_NATIVE_QUEUE_ROUND_ROBIN
            || s->started_workers <= 1 || s->affinity_window <= 1
            || s->head_skips[k] >= AFFINITY_MAX_HEAD_SKIPS
            || s->actors[head].last_carrier1 == (uint32_t)self + 1) {
        s->head_skips[k] = 0;
        return head;
    }
    uint32_t cursor = s->actors[head].rq_next[k];
    for (uint32_t seen = 1; cursor != RQ_NIL && seen < s->affinity_window; ++seen) {
        if (s->actors[cursor].last_carrier1 == (uint32_t)self + 1) {
            ++s->head_skips[k];
            ++s->affine_picks;
            return cursor;
        }
        cursor = s->actors[cursor].rq_next[k];
    }
    s->head_skips[k] = 0;
    return head;
}
enum { MAX_LOCAL_CLAIMS = 4 };
static size_t pick_ready_locked(OresNativeActorScheduler* s, int k, CarrierSlot* slot) {
    if (!sharded_ready_class(s, k)) return pick_affine_locked(s, k, slot->index);
    const uint32_t local = slot->queues[k].head;
    if (local != RQ_NIL && slot->local_claims[k] < MAX_LOCAL_CLAIMS) return local;
    /* A home is a placement hint. Scan the configured slots, including
     * homes whose pthread has not been started yet. No work waits for it. */
    size_t victim = slot->next_victim[k];
    for (size_t visited = 0; visited < s->worker_count; ++visited) {
        const uint32_t peer = s->carrier_slots[victim].queues[k].head;
        if (victim != slot->index && peer != RQ_NIL) return peer;
        if (++victim == s->worker_count) victim = 0;
    }
    /* Caller holds the lock and ready_counts advertised this class. */
    if (local == RQ_NIL) abort();
    return local;
}

/* Update fairness and diagnostics only once the physical turn is granted. */
static void record_ready_claim_locked(OresNativeActorScheduler* s, int k,
        size_t actor, CarrierSlot* slot) {
    if (!sharded_ready_class(s, k)) return;
    const size_t home = actor % s->worker_count;
    if (home == slot->index) {
        if (slot->local_claims[k] < MAX_LOCAL_CLAIMS) ++slot->local_claims[k];
        return;
    }
    slot->local_claims[k] = 0;
    slot->next_victim[k] = (home + 1) % s->worker_count;
    if (s->stolen_turns != UINT64_MAX) ++s->stolen_turns;
}
/* WAKE goes before new tasks, and both before DATA, but not for ever: work that
 * wakes at once again and again would keep everything else of its pool from
 * running. After this many turns the waiting class gets one. */
enum { MAX_PASSED_OVER = 16 };
static const int yielding_class[2] = { TURN_TASK, TURN_DATA };
static void record_passed_over_locked(OresNativeActorScheduler* s, int kind) {
    if (kind == TURN_CONTROL || kind == TURN_CLEANUP) return;
    for (int i = 0; i < 2; ++i) {
        const int waiting = yielding_class[i];
        if (kind == waiting || !s->ready_counts[waiting]) s->passed_over[i] = 0;
        else if (s->passed_over[i] < MAX_PASSED_OVER) ++s->passed_over[i];
    }
}
static int find_ready(OresNativeActorScheduler* s, size_t* actor, int* kind,
        size_t recent_actor, unsigned consecutive, CarrierSlot* slot) {
    if (s->ready_counts[TURN_CONTROL]) {
        /* Supervisor CONTROL stays strict FIFO: priority, not locality. */
        *actor = s->queues[TURN_CONTROL].head; *kind = TURN_CONTROL;
        return 1;
    }
    for (int i = 0; i < 2; ++i) {
        if (s->passed_over[i] < MAX_PASSED_OVER || !s->ready_counts[yielding_class[i]]) continue;
        *kind = yielding_class[i];
        *actor = pick_ready_locked(s, *kind, slot);
        return 1;
    }
    if (s->ready_counts[TURN_WAKE]) {
        *actor = pick_ready_locked(s, TURN_WAKE, slot); *kind = TURN_WAKE;
        return 1;
    }
    if (s->ready_counts[TURN_TASK]) {
        *actor = pick_ready_locked(s, TURN_TASK, slot); *kind = TURN_TASK;
        return 1;
    }
    if (s->ready_counts[TURN_CLEANUP]) {
        *actor = s->queues[TURN_CLEANUP].head; *kind = TURN_CLEANUP;
        return 1;
    }
    const int data_ready = s->ready_counts[TURN_DATA] != 0;
    if (s->ready_counts[TURN_COOPERATE]) {
        if (!data_ready || s->prefer_cooperate) {
            *actor = pick_ready_locked(s, TURN_COOPERATE, slot);
            *kind = TURN_COOPERATE;
            return 1;
        }
    }
    if (s->queue_policy == ORES_NATIVE_QUEUE_AUTO
            && recent_actor < s->actor_count && consecutive < 2
            && !s->actors[recent_actor].active
            && lane_may_start_data(&s->actors[recent_actor])) {
        *actor = recent_actor; *kind = TURN_DATA;
        return 1;
    }
    if (data_ready) {
        *actor = pick_ready_locked(s, TURN_DATA, slot); *kind = TURN_DATA;
        return 1;
    }
    return 0;
}
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
/* The highest class in which this lane has work, in the order of find_ready. */
static int controlled_class(const OresNativeActorScheduler* s, size_t i) {
    const unsigned char* ready = s->actors[i].rq_in;
    if (ready[TURN_WAKE]) return TURN_WAKE;
    if (ready[TURN_TASK]) return TURN_TASK;
    if (ready[TURN_COOPERATE] && (s->prefer_cooperate || !ready[TURN_DATA])) return TURN_COOPERATE;
    return ready[TURN_DATA] ? TURN_DATA : TURN_CLASSES;
}
/* Lets time pass until at least one timer is due and has published its wake. */
static void controlled_time_locked(OresNativeActorScheduler* s) {
    size_t published = 0;
    while (!published && s->timer_wheel->size) {
        const uint64_t now = timer_now_locked(s);
        const uint64_t next = ores_timer_wheel_next_deadline_ns(s->timer_wheel);
        /* A bucket boundary can come before the deadline it stands for. */
        atto_schedule_clock_advance(next > now ? next - now : 1000000);
        s->timer_next = 0;
        published = poll_timers_locked(s);
    }
    atto_schedule_record("C %llu", (unsigned long long)atto_schedule_clock_ns());
}
enum { TIME_NONE, TIME_TIMER, TIME_ACTOR_LIMIT, TIME_LIMIT };
/* What the clock reaches next. An actor's timer on continuation slot 1 is the
 * limit of its cleanup, and belongs to no receive. */
static int controlled_next_time(const OresNativeActorScheduler* s) {
    uint64_t timer = UINT64_MAX, limit = UINT64_MAX;
    const OresTimerWheel* wheel = s->timer_wheel;
    /* This runs at every step, so it looks at the timers and not at every wake. */
    for (uint32_t i = 0, left = wheel ? wheel->size : 0; left; ++i) {
        if (i == wheel->capacity) abort();
        if (wheel->where[i] == ORES_TW_FREE) continue;
        --left;
        const uint64_t slot = wheel->payload[i] / s->wake_credits_per_actor;
        const WakeCredit* w = &s->actors[slot].wakes[wheel->payload[i] % s->wake_credits_per_actor];
        uint64_t* least = slot && w->ticket.continuation_slot == 1 ? &limit : &timer;
        if (wheel->deadline[i] < *least) *least = wheel->deadline[i];
    }
    if (s->control_deadline && s->control_deadline < timer && s->control_deadline < limit)
        return TIME_LIMIT;
    if (limit < timer) return TIME_ACTOR_LIMIT;
    return timer < UINT64_MAX ? TIME_TIMER : TIME_NONE;
}
/* Nothing can run before the limit, so time passes until then. */
static void controlled_expire_locked(OresNativeActorScheduler* s) {
    const int64_t time = ATTO_SCHEDULE_TIME;
    const uint64_t now = timer_now_locked(s), deadline = s->control_deadline;
    void (*const expire)(void*) = s->control_expire;
    (void)atto_schedule_pick(&time, 1, 0);
    atto_schedule_record("D -1 T -1");
    if (deadline > now) atto_schedule_clock_advance(deadline - now);
    atto_schedule_record("C %llu", (unsigned long long)atto_schedule_clock_ns());
    s->control_deadline = 0;
    unlock(s);
    expire(s->control_context);
    lock(s);
}
/* One carrier runs everything, so any lane with work could be the next one to
 * reach a carrier in a real run, and a timer could fire before any of them.
 * CONTROL and CLEANUP turns run no guest code and keep their priority. */
static int controlled_ready_locked(OresNativeActorScheduler* s, size_t* actor, int* kind,
        size_t recent_actor, unsigned consecutive, CarrierSlot* slot) {
    static const char names[TURN_CLASSES] = { 'm', 't', 'w', 'c', 'x', 'y' };
    enum { MAX_LANES = 1024 };
    int64_t lanes[MAX_LANES + 2];
    for (;;) {
        const int found = find_ready(s, actor, kind, recent_actor, consecutive, slot);
        if (found && (*kind == TURN_CONTROL || *kind == TURN_CLEANUP)) return 1;
        size_t count = 0, preferred = 0;
        for (size_t i = 0; i < s->actor_count; ++i) {
            if (controlled_class(s, i) == TURN_CLASSES) continue;
            if (count == MAX_LANES) abort();
            if (found && i == *actor) preferred = count;
            lanes[count++] = (int64_t)i;
        }
        /* The tasks of main share its lane. One that has not started yet can go
         * before one that is ready to continue. */
        if (s->actors[0].rq_in[TURN_WAKE] && s->actors[0].rq_in[TURN_TASK]) lanes[count++] = ATTO_SCHEDULE_TASK;
        const int timers = s->timer_wheel && s->timer_wheel->size;
        const int next = timers ? controlled_next_time(s) : TIME_NONE;
        if (!count && (!timers || s->io_armed || next == TIME_LIMIT)) return 0;
        if (timers && (!count || next == TIME_TIMER)) lanes[count++] = ATTO_SCHEDULE_TIME;
        const size_t chosen = atto_schedule_pick(lanes, count, preferred);
        char text[64 + (MAX_LANES + 2) * 8];
        int used = 0;
        for (size_t i = 0; i < count; ++i)
            used += snprintf(text + used, sizeof text - (size_t)used, " %lld", (long long)lanes[i]);
        const int time = lanes[chosen] == ATTO_SCHEDULE_TIME;
        if (lanes[chosen] == ATTO_SCHEDULE_TASK) {
            *actor = 0;
            *kind = TURN_TASK;
        } else if (!time) {
            *actor = (size_t)lanes[chosen];
            *kind = controlled_class(s, *actor);
        }
        atto_schedule_record("D %lld %c%s", (long long)lanes[chosen], time ? 'T' : names[*kind], text);
        if (!time) return 1;
        controlled_time_locked(s);
    }
}
/* Nothing can run. Other threads may still hand over work, and a descriptor
 * may become ready; otherwise only a deadlock is left. */
static void controlled_wait_locked(OresNativeActorScheduler* s) {
    if (s->io_armed) {
        const int timers = s->timer_wheel && s->timer_wheel->size;
        s->timer_keeper_waiting = 1;
        io_keeper_park_locked(s, timers || s->control_deadline ? 20000000 : UINT64_MAX);
        s->timer_keeper_waiting = 0;
        if (!s->runnable_lanes && controlled_next_time(s) == TIME_LIMIT) {
            controlled_expire_locked(s);
        } else if (timers && !s->runnable_lanes) {
            const int64_t time = ATTO_SCHEDULE_TIME;
            (void)atto_schedule_pick(&time, 1, 0);
            atto_schedule_record("D -1 T -1");
            controlled_time_locked(s);
        }
        return;
    }
    if (s->timer_wheel && s->timer_wheel->size) {
        controlled_expire_locked(s); /* the only reason to get here with a timer */
        return;
    }
    const uint64_t epoch = atomic_load_explicit(&s->work_epoch, memory_order_relaxed);
    struct timespec until;
    if (clock_gettime(CLOCK_REALTIME, &until) != 0) abort();
    until.tv_sec += 1;
    flush_ready_signals_locked(s);
    ++s->idle_waiters;
    const int rc = pthread_cond_timedwait(&s->ready, &s->lock, &until);
    --s->idle_waiters;
    if (rc != 0 && rc != ETIMEDOUT) abort();
    if (rc == ETIMEDOUT && !s->retired
            && epoch == atomic_load_explicit(&s->work_epoch, memory_order_relaxed)) {
        if (s->control_deadline) {
            controlled_expire_locked(s);
            return;
        }
        unlock(s);
        atto_schedule_idle();
        lock(s);
    }
}
void ores_native_actor_scheduler_control_schedule(OresNativeActorScheduler* s) {
    lock(s);
    s->schedule_controlled = 1;
    unlock(s);
}
void ores_native_actor_scheduler_control_limit(OresNativeActorScheduler* s,
        uint64_t deadline_ns, void (*expire)(void*), void* context) {
    lock(s);
    s->control_deadline = deadline_ns;
    s->control_expire = expire;
    s->control_context = context;
    unlock(s);
}
#endif
static inline void cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    atomic_signal_fence(memory_order_seq_cst);
#endif
}
static uint64_t monotonic_ns(void) {
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    if (atto_schedule_active()) return atto_schedule_clock_ns();
#endif
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) abort();
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
/* Observation only: a missing clock cannot change scheduler outcomes. */
static unsigned observe_wake_clock(uint64_t* out) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0
            || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L
            || (uint64_t)ts.tv_sec > (UINT64_MAX - (uint64_t)ts.tv_nsec) / UINT64_C(1000000000))
        return 0;
    *out = (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
    return 1;
}
/* Busy-poll the work epoch for at most budget_ns without holding the lock.
 * Bounded by construction: a spinning carrier always parks afterwards. */
static void spin_for_work(OresNativeActorScheduler* s, uint64_t epoch,
        uint32_t budget_ns) {
    const uint64_t deadline = monotonic_ns() + budget_ns;
    for (unsigned n = 1;; ++n) {
        if (atomic_load_explicit(&s->work_epoch, memory_order_acquire) != epoch)
            return;
        cpu_relax();
        /* Read the clock only every 64 polls; it costs more than a poll. */
        if ((n & 63u) == 0 && monotonic_ns() >= deadline) return;
    }
}
static void detach_channel_wait_locked(WakeCredit* w) {
    ChannelWaitQueue* queue = w->channel_queue;
    if (!queue) return;
    if (w->channel_prev) w->channel_prev->channel_next = w->channel_next;
    else queue->head = w->channel_next;
    if (w->channel_next) w->channel_next->channel_prev = w->channel_prev;
    else queue->tail = w->channel_prev;
    --queue->count;
    w->channel_queue = NULL;
    w->channel_prev = w->channel_next = NULL;
}

/* Scheduler-owned waits have no external owner to release them after STOP.
 * Unlink them before returning the wake credit or reporting terminal state. */
static void drop_lane_waits_locked(OresNativeActorScheduler* s, size_t i) {
    ActorLane* lane = &s->actors[i];
    if (lane->critical_slot1) cancel_critical_locked(s, i);
    if (!lane->wakes || !lane->wake_live) return;
    if (!s->timer_wheel && !s->io_enabled && !s->channels && !s->scalar_join.waiter) return;
    for (size_t k = 0; k < s->wake_credits_per_actor; ++k) {
        WakeCredit* w = &lane->wakes[k];
        if (!w->timer && !w->io_watch && !w->channel_queue && w != s->scalar_join.waiter) continue;
        if (w->state != WAKE_TRANSFERRED || !s->reserved_wakes) abort();
        if (w->timer) {
            (void)ores_timer_wheel_cancel(s->timer_wheel, w->timer);
            ++s->timers_cancelled;
        }
        if (w->io_watch) { io_release_watch_locked(s, w->io_watch); ++s->io_cancelled; }
        detach_channel_wait_locked(w);
        if (w == s->scalar_join.waiter) s->scalar_join.waiter = NULL;
        w->timer = 0;
        w->periodic_epoch = w->periodic_period = w->periodic_last = w->periodic_deadline = 0;
        w->periodic_timer_won = 0;
        w->io_watch = 0;
        --s->reserved_wakes;
        --lane->wake_live;
        w->state = WAKE_EMPTY;
        w->ticket = (OresNativeWakeTicket){0};
        w->originating_data_mail = 0;
    }
}
static void maybe_finish_stopped_locked(OresNativeActorScheduler* s, size_t i) {
    ActorLane* lane = &s->actors[i];
    if (lane->retired) drop_lane_waits_locked(s, i);
    if (!lane->retired || lane->active || lane_has_work(lane)
            || lane->failure_state == 1 || lane->failure_state == 2
            || lane->wake_live || lane->retained_live || lane->cleanup_failed || lane->resource_loans)
        return;
    if (ores_execution_phase(&lane->authority) == ORES_EXEC_STOPPING
            && !ores_execution_retired(&lane->authority, lane->generation))
        abort();
    publish_terminal_locked(s, i);
    pthread_cond_broadcast(&s->drained);
}
static void release_wake_locked(OresNativeActorScheduler* s,
        size_t i, WakeCredit* credit) {
    ActorLane* lane = &s->actors[i];
    if (!lane->wake_live || !credit || (credit->state != WAKE_RESERVED
            && credit->state != WAKE_TRANSFERRED) || !s->reserved_wakes)
        abort();
    if (credit->timer) {
        (void)ores_timer_wheel_cancel(s->timer_wheel, credit->timer);
        credit->timer = 0;
    }
    if (credit->io_watch) {
        io_release_watch_locked(s, credit->io_watch);
        credit->io_watch = 0;
    }
    detach_channel_wait_locked(credit);
    --s->reserved_wakes;
    --lane->wake_live;
    credit->state = WAKE_EMPTY;
    credit->ticket = (OresNativeWakeTicket){0};
    credit->originating_data_mail = 0;
    maybe_finish_stopped_locked(s, i);
}
/* Read back this carrier's OS affinity: a successful pthread_attr call is
 * not evidence (docs/HUNGRY_ACTOR_AUDIT.md). True only when the thread is
 * restricted to exactly its configured CPU and is currently running on it. */
static int observe_carrier_affinity(const OresNativeActorScheduler* s,
        size_t index) {
#if defined(__linux__)
    if (!s->cpu_affinity_configured || !s->cpu_count) return 0;
    const uint32_t want = s->cpus[index % s->cpu_count];
    cpu_set_t actual;
    CPU_ZERO(&actual);
    if (sched_getaffinity(0, sizeof(actual), &actual) != 0) /* 0: this thread. Android has no pthread form */
        return 0;
    return CPU_COUNT(&actual) == 1 && CPU_ISSET(want, &actual)
        && sched_getcpu() == (int)want;
#else
    (void)s; (void)index;
    return 0;
#endif
}
static void run_carrier(CarrierSlot* slot,
        OresNativeActorAfterTurnFn after_turn, void* after_context) {
    OresNativeActorScheduler* s = slot->scheduler;
    size_t recent_actor = SIZE_MAX;
    unsigned consecutive = 0;
    const int affinity_observed = observe_carrier_affinity(s, slot->index);
    /* The lock is held at the top of every iteration: a finished turn's
     * bookkeeping and the next dispatch share one critical section. */
    lock(s);
    slot->affinity_observed = affinity_observed;
    if (s->observe_carriers) {
        slot->observation.thread_identity = ores_native_caller_identity_bind();
        if (!slot->observation.thread_identity) abort();
#if defined(__linux__)
        const long tid = syscall(SYS_gettid);
        if (tid <= 0) abort();
        slot->observation.os_thread_id = (uint64_t)tid;
#elif defined(__APPLE__)
        if (pthread_threadid_np(NULL, &slot->observation.os_thread_id) != 0) abort();
#endif
    }
    ++s->carriers_checked_in;
    pthread_cond_broadcast(&s->drained); /* prestart waits for check-in */
    for (;;) {
        size_t i = 0;
        int kind = 0;
        int gate_held = 0;
        int spun = 0;
        int woken = 0;
        for (;;) {
            /* TIMERS: expired deadlines become READY wakes before dispatch. */
            if (s->timer_wheel && s->timer_wheel->size) {
                if (s->observe_carriers) ++slot->observation.timer_polls;
                (void)poll_timers_locked(s);
            }
            /* WAKE (I/O): bounded-rate nonblocking readiness poll while busy. */
            if (s->io_armed) {
                (void)poll_io_nonblocking_locked(s,
                    s->observe_carriers ? &slot->observation.io_polls : NULL);
            }
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
            if (s->schedule_controlled) {
                if (controlled_ready_locked(s, &i, &kind, recent_actor, consecutive, slot)) break;
                if (s->retired && !s->outstanding) {
                    unlock(s);
                    return;
                }
                controlled_wait_locked(s);
                continue;
            }
#endif
            int found = find_ready(s, &i, &kind, recent_actor, consecutive, slot);
            if (found && (!s->physical_turn_gate
                    || ores_native_turn_gate_try_acquire(s->physical_turn_gate))) {
                gate_held = s->physical_turn_gate != NULL;
                break;
            }
            /* No actor turn begins when the process-wide permit is full.
             * Remain idle on the scheduler condition, not in a guest await
             * or blocking lock. The releasing domain broadcasts wakeups. */
            if (s->retired && !s->outstanding) {
                unlock(s);
                return;
            }
            /* Register before the final permit recheck. A release which saw
             * zero waiters cannot race us into sleeping with a free token;
             * a later release will acquire this scheduler mutex only after
             * cond_wait has atomically released it. */
            OresNativePhysicalTurnGate* gate = s->physical_turn_gate;
            const int waiting_on_gate = found && gate != NULL;
            if (!waiting_on_gate && s->idle_spin_ns && !spun) {
                /* Bounded busy-poll before parking: a handoff that lands
                 * within the budget costs a cache-line transfer instead of a
                 * kernel sleep + wake. Producers skip the cond signal while a
                 * spinner exists, which is safe because every decision below
                 * is re-made under the lock before this carrier can park. */
                const uint64_t epoch =
                    atomic_load_explicit(&s->work_epoch, memory_order_acquire);
                ++s->spinners;
                unlock(s);
                spin_for_work(s, epoch, s->idle_spin_ns);
                lock(s);
                --s->spinners;
                spun = 1;
                continue;
            }
            if (waiting_on_gate) {
                atomic_fetch_add_explicit(&gate->waiting, 1, memory_order_acq_rel);
                if (ores_native_turn_gate_try_acquire(gate)) {
                    atomic_fetch_sub_explicit(&gate->waiting, 1, memory_order_acq_rel);
                    gate_held = 1;
                    break;
                }
            }
            if (!waiting_on_gate && !s->timer_keeper_waiting
                    && ((s->timer_wheel && s->timer_wheel->size) || s->io_armed)) {
                /* Become the single keeper: park until the nearest timer
                 * deadline, I/O readiness, or a signal; never longer. */
                /* Poll and park use the same cached lower bound. A newly
                 * armed timer's hierarchical bucket boundary can precede
                 * its actual deadline by many ticks. Recomputing that
                 * boundary here while poll_timers_locked still waits for
                 * timer_next would spin under the scheduler lock. */
                const uint64_t next = s->timer_wheel && s->timer_wheel->size
                    ? s->timer_next : UINT64_MAX;
                const uint64_t now = timer_now_locked(s);
                if (next > now) {
                    s->timer_keeper_waiting = 1;
                    s->timer_wait_until = next;
                    if (s->io_enabled) {
                        if (s->observe_carriers) ++slot->observation.io_parks;
                        io_keeper_park_locked(s, next == UINT64_MAX ? UINT64_MAX : next - now);
                    } else {
                        timer_keeper_wait_locked(s, next - now);
                    }
                    s->timer_keeper_waiting = 0;
                    s->timer_wait_until = UINT64_MAX;
                    /* If this keeper leaves for work, let an idle carrier
                     * take over the deadline/readiness watch. */
                    if ((s->timer_wheel && s->timer_wheel->size) || s->io_armed)
                        call_keeper_locked(s);
                }
                spun = 0;
                continue;
            }
            ++s->idle_waiters;
            flush_ready_signals_locked(s);
            if (pthread_cond_wait(&s->ready, &s->lock) != 0) abort();
            --s->idle_waiters;
            s->keeper_called = 0;
            woken = 1;
            spun = 0;
            if (waiting_on_gate) {
                atomic_fetch_sub_explicit(&gate->waiting, 1, memory_order_acq_rel);
            }
        }
        record_ready_claim_locked(s, kind, i, slot);
        record_passed_over_locked(s, kind);
        if (s->ready_counts[TURN_DATA] && s->ready_counts[TURN_COOPERATE]) {
            if (kind == TURN_COOPERATE) s->prefer_cooperate = 0;
            if (kind == TURN_DATA) s->prefer_cooperate = 1;
        }
        consecutive = (i == recent_actor && kind == TURN_DATA)
                ? (consecutive < 2 ? consecutive + 1 : 2) : 1;
        recent_actor = i;
        ActorLane* lane = &s->actors[i];
        const uint32_t previous_carrier1 = lane->last_carrier1;
        const uint32_t current_carrier1 = (uint32_t)slot->index + 1;
        /* Reuse the existing per-actor hint, while the dispatch lock is
         * held; never consult OS thread ids or add global cache-line writes. */
        if (previous_carrier1 && previous_carrier1 != current_carrier1) {
            if (s->carrier_migrations != UINT64_MAX) ++s->carrier_migrations;
            if ((kind == TURN_WAKE || kind == TURN_TASK || kind == TURN_COOPERATE)
                    && s->continuation_migrations != UINT64_MAX)
                ++s->continuation_migrations;
        }
        lane->last_carrier1 = current_carrier1;
        uint64_t payload = 0;
        uint64_t original_mail_sequence = 0;
        OresNativeActorTerminalFailure failure = {0};
        OresNativeWakeTicket wake_ticket = {0};
        OresNativeWakeOutcome wake_outcome = ORES_NATIVE_WAKE_FAILED;
        /* Claim, not callback entry, serializes with panic under s->lock.
         * A suppressed READY turn still retires its physical credit below. */
        const int suppress_wake = kind == TURN_WAKE && lane->panic_fenced;
        WakeCredit* active_wake = NULL;
        OresNativeRetainedDataTicket cleanup_ticket = {0};
        int typed_failure = 0;
        size_t failure_child = SIZE_MAX;
        const int task_cancelled = (kind == TURN_TASK || kind == TURN_COOPERATE)
                && (lane->retired || lane->panic_fenced);
        if (kind == TURN_CONTROL) {
            /* Terminal failure receipts preempt generic CONTROL and USER. */
            if (lane->failure_head != RQ_NIL) {
                failure_child = lane->failure_head;
                ActorLane* child = &s->actors[failure_child];
                if (child->failure_state != 1) abort();
                lane->failure_head = child->failure_next;
                if (lane->failure_head == RQ_NIL) lane->failure_tail = RQ_NIL;
                child->failure_next = RQ_NIL;
                child->failure_state = 2;
                failure = child->failure;
                typed_failure = 1;
            } else {
                if (!lane->has_control) abort();
                payload = lane->control_payload;
                lane->control_is_failure = 0;
                lane->has_control = 0;
            }
        } else if (kind == TURN_CLEANUP) {
            if (!lane->cleanup_ready || !lane->cleanup_reserved
                    || !s->cleanup_callback || !lane->retained_live) abort();
            cleanup_ticket = lane->cleanup_ticket;
            if (cleanup_ticket.slot >= s->per_actor_capacity) abort();
            RetainedDataCredit* credit = &lane->retained[cleanup_ticket.slot];
            if (credit->state != RETAINED_PENDING || !credit->cleanup_reserved
                    || credit->generation != cleanup_ticket.slot_generation
                    || credit->execution_id != cleanup_ticket.execution_id) abort();
            credit->cleanup_reserved = 0;
            --lane->cleanup_reserved;
            lane->cleanup_ready = 0;
            lane->cleanup_ticket = (OresNativeRetainedDataTicket){0};
            lane->cleanup_running = 1;
            if (!s->reserved_cleanup_acceptances || s->accepted == UINT64_MAX) abort();
            --s->reserved_cleanup_acceptances;
            ++s->accepted;
        } else if (kind == TURN_WAKE) {
            for (size_t offset = 0; offset < s->wake_credits_per_actor; ++offset) {
                size_t w = (lane->wake_cursor + offset)
                    % s->wake_credits_per_actor;
                if (lane->wakes[w].state == WAKE_READY) {
                    active_wake = &lane->wakes[w];
                    lane->wake_cursor = (w + 1)
                        % s->wake_credits_per_actor;
                    break;
                }
            }
            if (!active_wake || !lane->wake_ready) abort();
            wake_ticket = active_wake->ticket;
            wake_outcome = active_wake->outcome;
            active_wake->claimed_clock_valid = observe_wake_clock(&active_wake->claimed_ns);
            active_wake->state = WAKE_EXECUTING;
            --lane->wake_ready;
        } else if (kind == TURN_COOPERATE) {
            payload = lane->cooperate_handle;
            if (!payload) abort();
            lane->cooperate_handle = 0;
        } else if (kind == TURN_TASK) {
            if (!lane->task_queued || !lane->tasks) abort();
            payload = lane->tasks[lane->task_head];
            if (++lane->task_head == s->task_capacity_per_actor)
                lane->task_head = 0;
            --lane->task_queued;
        } else {
            payload = lane->messages[lane->head];
            original_mail_sequence = lane->mail_sequences[lane->head];
            if (!original_mail_sequence) abort();
            if (++lane->head == s->per_actor_capacity) lane->head = 0;
            lane->queued--;
        }
        if (lane->active || lane->carrier_owner_valid) abort();
        if (!s->reserved_executions || !s->next_execution) abort();
        --s->reserved_executions;
        const uint64_t execution_id = s->next_execution;
        s->next_execution = execution_id == UINT64_MAX ? 0 : execution_id + 1;
        OresExecutionClaim execution_claim = {0};
        /* Only this scheduler can certify that the dequeued envelope was
         * admitted before retirement. Never time out an active guest owner. */
        if (!ores_execution_enter(&lane->authority, lane->generation,
                (uint64_t)(uintptr_t)&carrier_identity, 1, &execution_claim))
            abort();
        lane->active = 1;
        if (s->observe_carriers) {
            ++slot->observation.turns;
            if (kind == TURN_DATA) ++slot->observation.data_turns;
            if (kind == TURN_WAKE) ++slot->observation.wake_turns;
            if (kind == TURN_CONTROL) ++slot->observation.control_turns;
            if (++s->observed_running > s->observed_peak_running)
                s->observed_peak_running = s->observed_running;
        }
        lane->carrier_owner = pthread_self();
        lane->carrier_owner_valid = 1;
        /* An active lane leaves every ready queue until its turn completes. */
        rq_sync_locked(s, i);
        RQ_VALIDATE(s);
        /* Chain wake: if other lanes are still runnable, make sure another
         * carrier is coming for them instead of waiting for this turn. */
        if (rq_any_locked(s)) wake_one_locked(s);
        /* Perhaps it was called as the keeper, and found work instead. */
        if (woken && ((s->timer_wheel && s->timer_wheel->size) || s->io_armed))
            call_keeper_locked(s);
        unlock(s);

        // Actor identity is authorized only by the physical execution claim.
        executing_actor = (OresNativeActorRef){s->domain, (uint64_t)i, lane->generation};
        executing_claim = execution_claim;
        executing_data_mail_sequence = kind == TURN_DATA ? original_mail_sequence : 0;
        executing_context = (OresNativeExecutionContext){
            .id = {s->domain, execution_id},
            .allocation = lane->allocation_domain,
            .parent_execution = {0, 0},
            .continuation = {0, 0}
        };
        executing = s;
        executing_kind = kind;
        executing_wake_valid = kind == TURN_WAKE;
        executing_wake = wake_ticket;
        executing_wake_outcome = kind == TURN_WAKE
                ? wake_outcome : ORES_NATIVE_WAKE_FAILED;
        executing_retained_valid = 0;
        executing_retained_ticket = (OresNativeRetainedDataTicket){0};
        int cleanup_succeeded = 0;
        if (kind == TURN_CLEANUP) {
            cleanup_succeeded = s->cleanup_callback(s->context, i, cleanup_ticket) == 1;
            if (cleanup_succeeded
                    && !ores_native_actor_scheduler_abandon_retained_data(s, cleanup_ticket)) abort();
        } else if (typed_failure) s->panic_callback(s->context, i, failure);
        else if (kind == TURN_CONTROL)
            s->control_callback(s->context, i, payload);
        else if (kind == TURN_WAKE) {
            if (!suppress_wake) s->wake_callback(s->context, i, wake_ticket, wake_outcome);
        } else if (kind == TURN_TASK || kind == TURN_COOPERATE) {
            /* Already admitted tasks must receive cleanup, not guest code,
             * when STOP or PANIC won before their physical turn. */
            if (task_cancelled)
                s->task_cancel_callback(s->context, i, payload);
            else {
                executing_guest_task = 1;
                s->task_callback(s->context, i, payload);
                executing_guest_task = 0;
            }
        } else s->callback(s->context, i, payload);
        const OresNativeWakeTicket suspend_ticket = executing_suspend_ticket;
        const int suspend_valid = executing_suspend_valid;
        executing_suspend_valid = 0;
        executing_suspend_ticket = (OresNativeWakeTicket){0};
        const int data_retained = executing_retained_valid;
        const OresNativeRetainedDataTicket retained_ticket = executing_retained_ticket;
        executing_retained_valid = 0;
        executing_retained_ticket = (OresNativeRetainedDataTicket){0};
        executing_wake_valid = 0;
        executing_wake = (OresNativeWakeTicket){0};
        executing_wake_outcome = ORES_NATIVE_WAKE_FAILED;
        executing_actor = (OresNativeActorRef){0, 0, 0};
        executing_claim = (OresExecutionClaim){0};
        executing_data_mail_sequence = 0;
        executing_context = (OresNativeExecutionContext){0};
        executing = NULL;
        executing_kind = -1;

        lock(s);
        if (!lane->active || !lane->carrier_owner_valid
            || !pthread_equal(lane->carrier_owner, pthread_self())
            || !s->outstanding || s->completed == UINT64_MAX) abort();
        /* Leave the generation-checked guest execution claim first, but
         * keep lane.active/outstanding until the gate has completed its
         * cross-domain wakeup. Otherwise drain() may report quiescence and
         * the VM may destroy a scheduler while a gate-release callback is
         * still trying to signal that scheduler. Without a gate there is
         * nothing to release, so the turn finishes in this same section. */
        if (!ores_execution_leave(&lane->authority, execution_claim, 0)) abort();
        /* Same lock as terminal publication: no producer can interleave
         * between the physical claim release and classification. This is not
         * lane idleness or gate quiescence, and it never changes admission. */
        if (suspend_valid && !lane->retired) {
            WakeCredit* observed = matching_wake_locked(s, suspend_ticket);
            if (observed && (observed->state == WAKE_TRANSFERRED || observed->state == WAKE_READY)) {
                observed->data_release.kind = observed->state == WAKE_TRANSFERRED
                    ? ORES_NATIVE_DATA_RELEASE_PENDING : ORES_NATIVE_DATA_RELEASE_ALREADY_PUBLISHED;
                observed->data_release_valid = observe_wake_clock(&observed->data_release.released_ns);
            }
        }
        if (gate_held) {
            unlock(s);
            ores_native_turn_gate_release(s->physical_turn_gate);
            lock(s);
            if (!lane->active || !lane->carrier_owner_valid
                || !pthread_equal(lane->carrier_owner, pthread_self())
                || !s->outstanding || s->completed == UINT64_MAX) abort();
        }
        lane->active = 0;
        if (s->observe_carriers) {
            if (!s->observed_running) abort();
            --s->observed_running;
        }
        lane->carrier_owner_valid = 0;
        if (lane->critical_slot1
            && s->critical->admissions[lane->critical_slot1 - 1].execution == execution_id)
            release_critical_locked(s, i);
        if (kind == TURN_CLEANUP) {
            if (!lane->cleanup_running) abort();
            lane->cleanup_running = 0;
            if (!cleanup_succeeded) lane->cleanup_failed = 1;
        }
        if (kind == TURN_DATA && data_retained) {
            if (retained_ticket.actor.scheduler_domain != s->domain
                    || retained_ticket.actor.actor_slot != i
                    || retained_ticket.actor.generation != lane->generation
                    || retained_ticket.slot >= s->per_actor_capacity) abort();
            RetainedDataCredit* credit = &lane->retained[retained_ticket.slot];
            if (credit->state != RETAINED_IN_CALLBACK
                    || credit->generation != retained_ticket.slot_generation
                    || credit->execution_id != retained_ticket.execution_id
                    || !lane->retained_in_callback) abort();
            credit->state = RETAINED_PENDING;
            lane->retained_in_callback = 0;
            /* Original DATA receipt and mailbox credit remain outstanding. */
        } else {
            if (!s->outstanding || s->completed == UINT64_MAX) abort();
            --s->outstanding;
            ++s->completed;
            if (kind == TURN_DATA) {
                if (lane->processed_user_messages == UINT64_MAX) abort();
                ++lane->processed_user_messages;
            }
        }
        if (kind == TURN_WAKE) {
            if (!active_wake || active_wake->state != WAKE_EXECUTING
                    || !lane->wake_live || s->wakes_completed == UINT64_MAX)
                abort();
            active_wake->state = WAKE_EMPTY;
            active_wake->ticket = (OresNativeWakeTicket){0};
            active_wake->originating_data_mail = 0;
            --lane->wake_live;
            ++s->wakes_completed;
        }
        /* A lane contributes at most one runnable turn regardless of how
         * many DATA/CONTROL messages it owns. */
        if (!lane_has_work(lane)) {
            if (!s->runnable_lanes) abort();
            --s->runnable_lanes;
        }
        if (typed_failure) {
            if (failure_child >= s->actor_count
                    || s->actors[failure_child].failure_state != 2) abort();
            s->actors[failure_child].failure_state = 3;
            maybe_finish_stopped_locked(s, failure_child);
        }
        if (kind == TURN_CLEANUP && !cleanup_succeeded)
            pthread_cond_broadcast(&s->drained);
        /* STOP activates the next invocation's reserved cleanup after the
         * current physical lease retires. */
        if (lane->retired || lane->panic_fenced)
            activate_retained_cleanup_locked(s, i);
        if (kind == TURN_CONTROL) ++s->control_completed;
        /* Requeue at the tail if the lane still has work. No signal: this
         * carrier is about to look for its next turn itself, and the chain
         * wake at dispatch brings in another carrier for anything left. */
        rq_sync_locked(s, i);
        RQ_VALIDATE(s);
        maybe_finish_stopped_locked(s, i);
        if (lane->closing_channel1) {
            SchedulerChannel* channel = &s->channels[lane->closing_channel1 - 1];
            lane->closing_channel1 = 0;
            channel->close_pending = 0;
            if (!s->retired) close_channel_locked(s, channel);
        }
        if (!s->outstanding) {
            pthread_cond_broadcast(&s->drained);
            if (s->retired) wake_all_locked(s);
        }
        if (after_turn) {
            // Only the caller driver supplies a hook. All guest authority
            // and the physical dispatch have already been released.
            unlock(s);
            after_turn(after_context);
            lock(s);
        }
        /* Keep the lock: loop straight into the next dispatch. */
    }
}
static void* carrier(void* raw) {
    run_carrier((CarrierSlot*)raw, NULL, NULL);
    return NULL;
}

OresNativeActorScheduler* ores_native_actor_scheduler_open_on_caller(
        const OresNativeActorSchedulerOptions* options) {
    if (!options || options->workers != 1 || executing || running_caller_driver)
        return NULL;
    const uint64_t identity = ores_native_caller_identity_bind();
    if (!identity) return NULL;
    OresNativeActorScheduler* s = ores_native_actor_scheduler_open_with_options(options);
    if (s) {
        s->caller_state = CARRIER_CALLER_READY;
        s->caller_identity = identity;
    }
    return s;
}

int ores_native_actor_scheduler_run_on_caller(
        OresNativeActorScheduler* s, OresNativeActorAfterTurnFn after_turn, void* context) {
    if (!s || executing || running_caller_driver) return 0;
    lock(s);
    const int owns = s->caller_state == CARRIER_CALLER_READY
        && ores_native_caller_identity_matches(s->caller_identity);
    if (owns) s->caller_state = CARRIER_CALLER_RUNNING;
    unlock(s);
    if (!owns) return 0;

    running_caller_driver = 1;
    run_carrier(&s->carrier_slots[0], after_turn, context);
    running_caller_driver = 0;

    lock(s);
    s->caller_state = CARRIER_CALLER_RETURNED;
    pthread_cond_broadcast(&s->drained);
    unlock(s);
    return 1;
}

OresNativeActorScheduler* ores_native_actor_scheduler_open_with_wakes(
    size_t actors, size_t capacity, size_t workers,
    OresNativeActorTaskFn callback, OresNativeActorTaskFn control_callback,
    OresNativeActorPanicFn panic_callback, OresNativeActorWakeFn wake_callback,
    void* ctx) {
    const OresNativeActorSchedulerOptions options = {
        .actor_count = actors, .per_actor_capacity = capacity, .workers = workers,
        .on_message = callback, .on_control = control_callback,
        .on_panic = panic_callback, .on_wake = wake_callback, .ctx = ctx,
        .lock_protocol = ORES_NATIVE_SCHEDULER_LOCK_PRIORITY_INHERIT,
    };
    return ores_native_actor_scheduler_open_with_options(&options);
}
OresNativeActorScheduler* ores_native_actor_scheduler_open_with_options(
    const OresNativeActorSchedulerOptions* options) {
    if (!options) return NULL;
    const size_t actors = options->actor_count;
    const size_t capacity = options->per_actor_capacity;
    const size_t workers = options->workers;
    OresNativeActorTaskFn callback = options->on_message;
    OresNativeActorTaskFn control_callback = options->on_control;
    OresNativeActorPanicFn panic_callback = options->on_panic;
    OresNativeActorWakeFn wake_callback = options->on_wake;
    OresNativeActorTaskFn task_callback = options->on_task;
    OresNativeActorTaskFn task_cancel_callback = options->on_task_cancel;
    void* ctx = options->ctx;
    const OresNativeSchedulerLockProtocol protocol = options->lock_protocol;
    if (protocol != ORES_NATIVE_SCHEDULER_LOCK_PRIORITY_INHERIT
            && protocol != ORES_NATIVE_SCHEDULER_LOCK_THROUGHPUT)
        return NULL;
    if (!!task_callback != !!task_cancel_callback) return NULL;
    if (!callback || !actors || actors > ORES_NATIVE_SCHEDULER_MAX_ACTORS
        || actors > SIZE_MAX / ORES_NATIVE_WAKE_CREDITS_PER_ACTOR
        || actors > SIZE_MAX / ORES_NATIVE_TASK_SLOTS_PER_ACTOR
        || !capacity || capacity > 65536
        || !workers || workers > MAX_CARRIERS || actors > SIZE_MAX / capacity)
        return NULL;
    OresNativeActorScheduler* s = (OresNativeActorScheduler*)calloc(1, sizeof(*s));
    if (s) s->affinity_window = AFFINITY_WINDOW_DEFAULT;
    if (!s) return NULL;
    size_t initialized = 0;
    s->actors = (ActorLane*)calloc(actors, sizeof(ActorLane));
    s->slots = (uint64_t*)calloc(actors * capacity, sizeof(uint64_t));
    s->retained_slots = (RetainedDataCredit*)calloc(actors * capacity, sizeof(RetainedDataCredit));
    s->sequence_slots = (uint64_t*)calloc(actors * capacity, sizeof(uint64_t));
    if (task_callback) s->task_slots = (uint64_t*)calloc(
        actors * ORES_NATIVE_TASK_SLOTS_PER_ACTOR, sizeof(uint64_t));
    if (wake_callback) s->wake_slots = (WakeCredit*)calloc(
        actors * ORES_NATIVE_WAKE_CREDITS_PER_ACTOR, sizeof(WakeCredit));
    s->threads = (pthread_t*)calloc(workers, sizeof(pthread_t));
    s->carrier_slots = (CarrierSlot*)calloc(workers, sizeof(CarrierSlot));
    if (!s->actors || !s->slots || !s->sequence_slots || !s->retained_slots
            || (task_callback && !s->task_slots)
            || (wake_callback && !s->wake_slots)
            || !s->threads || !s->carrier_slots)
        goto allocation_failed;
    for (size_t w = 0; w < workers; ++w) {
        s->carrier_slots[w] = (CarrierSlot){ .scheduler = s, .index = w };
        for (int k = 0; k < TURN_CLASSES; ++k)
            s->carrier_slots[w].queues[k] = (ReadyQueue){RQ_NIL, RQ_NIL};
    }
    for (int k = 0; k < TURN_CLASSES; ++k)
        s->queues[k] = (ReadyQueue){RQ_NIL, RQ_NIL};
    atomic_init(&s->work_epoch, 0);
    s->domain = allocate_scheduler_domain();
    if (!s->domain) goto allocation_failed;
    s->actor_count = actors;
    s->wake_credits_per_actor = ORES_NATIVE_WAKE_CREDITS_PER_ACTOR;
    s->task_capacity_per_actor = ORES_NATIVE_TASK_SLOTS_PER_ACTOR;
    s->next_execution = 1;
    s->per_actor_capacity = capacity;
    s->worker_count = workers;
    s->callback = callback;
    s->control_callback = control_callback;
    s->panic_callback = panic_callback;
    s->wake_callback = wake_callback;
    s->task_callback = task_callback;
    s->task_cancel_callback = task_cancel_callback;
    s->context = ctx;
    for (size_t i = 0; i < actors; ++i) {
        for (int k = 0; k < TURN_CLASSES; ++k)
            s->actors[i].rq_next[k] = s->actors[i].rq_prev[k] = RQ_NIL;
        s->actors[i].failure_head = s->actors[i].failure_tail = RQ_NIL;
        s->actors[i].failure_next = RQ_NIL;
        s->actors[i].messages = s->slots + i * capacity;
        s->actors[i].retained = s->retained_slots + i * capacity;
        s->actors[i].mail_sequences = s->sequence_slots + i * capacity;
        s->actors[i].tasks = task_callback
            ? s->task_slots + i * s->task_capacity_per_actor : NULL;
        s->actors[i].wakes = wake_callback
            ? s->wake_slots + i * s->wake_credits_per_actor : NULL;
        if (!ores_execution_init(&s->actors[i].authority)) goto allocation_failed;
        ++initialized;
    }
    if (!init_scheduler_mutex(s, protocol)) goto allocation_failed;
    if (pthread_cond_init(&s->ready, NULL) != 0) {
        pthread_mutex_destroy(&s->lock);
        goto allocation_failed;
    }
    if (pthread_cond_init(&s->drained, NULL) != 0) {
        pthread_cond_destroy(&s->ready);
        pthread_mutex_destroy(&s->lock);
        goto allocation_failed;
    }
    /* Metadata-only bootstrap. The first accepted message starts carriers. */
    return s;
allocation_failed:
    for (size_t i = 0; i < initialized; ++i)
        if (!ores_execution_destroy(&s->actors[i].authority)) abort();
    free(s->carrier_slots);
    free(s->threads);
    free(s->slots);
    free(s->sequence_slots);
    free(s->task_slots);
    free(s->wake_slots);
    free(s->retained_slots);
    free(s->actors);
    free(s);
    return NULL;
}
OresNativeActorScheduler* ores_native_actor_scheduler_open_typed_control(
    size_t actors, size_t capacity, size_t workers,
    OresNativeActorTaskFn callback, OresNativeActorTaskFn control_callback,
    OresNativeActorPanicFn panic_callback, void* ctx) {
    return ores_native_actor_scheduler_open_with_wakes(
        actors, capacity, workers, callback, control_callback,
        panic_callback, NULL, ctx);
}
OresNativeActorScheduler* ores_native_actor_scheduler_open_control(
    size_t actors, size_t capacity, size_t workers,
    OresNativeActorTaskFn callback, OresNativeActorTaskFn control_callback,
    void* ctx) {
    return ores_native_actor_scheduler_open_typed_control(
        actors, capacity, workers, callback, control_callback, NULL, ctx);
}
OresNativeActorScheduler* ores_native_actor_scheduler_open(
    size_t actors, size_t capacity, size_t workers,
    OresNativeActorTaskFn callback, void* ctx) {
    return ores_native_actor_scheduler_open_control(
        actors, capacity, workers, callback, NULL, ctx);
}
static int matching(OresNativeActorScheduler* s, OresNativeActorRef ref) {
    return s && ref.scheduler_domain == s->domain
        && ref.actor_slot < s->actor_count
        && ref.generation != 0
        && s->actors[ref.actor_slot].spawned
        && s->actors[ref.actor_slot].generation == ref.generation;
}
/* The scheduler and its bounded queues exist at VM bootstrap, but no OS
 * carriers are created until runnable work is actually admitted. Creation is
 * under the scheduler mutex: competing producers cannot over-provision or
 * race destruction. Workers follow DISTINCT occupied actor lanes, not the
 * number of queued messages: one serialized actor cannot wake five idle
 * pthreads just by filling its own mailbox. Failed creation never
 * acknowledges an unserviceable first message. */
static int create_carrier(pthread_t* tid, void* context) {
#ifdef ORESLANG_NATIVE_TEST_PTHREAD_CREATE_FAILURE
    /* Fail exactly the next OS worker creation, without ever linking this
     * fault injector into the production ABI or exported symbol table. */
    if (atomic_exchange_explicit(
            &fail_next_carrier_create, 0, memory_order_relaxed))
        return EAGAIN;
#endif
    CarrierSlot* slot = (CarrierSlot*)context;
    OresNativeActorScheduler* s = slot->scheduler;
    if (!s->explicit_carrier_policy && !s->cpu_affinity_configured)
        return pthread_create(tid, NULL, carrier, context);

    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc != 0) return rc;
    if (s->explicit_carrier_policy) {
#if !defined(__ANDROID__) || __ANDROID_API__ >= 28 /* older ones always take the attributes */
        rc = pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
#endif
        if (rc == 0) rc = pthread_attr_setschedpolicy(&attr, s->carrier_policy);
        if (rc == 0) {
            struct sched_param param = {0};
            param.sched_priority = s->carrier_priority;
            rc = pthread_attr_setschedparam(&attr, &param);
        }
    }
#if defined(__linux__) && defined(__GLIBC__)
    /* Pin in the attributes, not after start: the carrier never executes an
     * instruction (or takes a turn) on a CPU outside its reservation. */
    if (rc == 0 && s->cpu_affinity_configured) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(s->cpus[slot->index % s->cpu_count], &set);
        rc = pthread_attr_setaffinity_np(&attr, sizeof(set), &set);
    }
#elif defined(__linux__)
    /* musl has no pthread_attr_setaffinity_np. Pinning after start would let
     * the carrier run outside its reservation, so pinned schedulers fail
     * closed here; unpinned schedulers are unaffected. */
    if (rc == 0 && s->cpu_affinity_configured) rc = ENOTSUP;
#endif
    if (rc == 0) rc = pthread_create(tid, &attr, carrier, context);
    if (pthread_attr_destroy(&attr) != 0) abort();
    return rc;
}
static int execution_slot_available_locked(OresNativeActorScheduler* s) {
    /* reserved_executions counts admitted turns that have not yet claimed an
     * execution id. Keep enough remaining ids for every reservation so
     * exhaustion is reported at admission rather than crashing a carrier. */
    return s->next_execution != 0
        && s->reserved_executions <= UINT64_MAX - s->next_execution
        && s->reserved_wakes <= UINT64_MAX - s->next_execution
                                   - s->reserved_executions;
}
static int ensure_workers_locked(OresNativeActorScheduler* s, size_t required) {
    if (required > s->worker_count) required = s->worker_count;
    if (s->caller_state != CARRIER_THREADS)
        return s->caller_state != CARRIER_CALLER_RETURNED;
    while (s->started_workers < required) {
        if (create_carrier(&s->threads[s->started_workers],
                &s->carrier_slots[s->started_workers]) != 0)
            break;
        ++s->started_workers;
    }
    /* An existing busy carrier cannot be counted as additional capacity.
     * Never acknowledge another independent lane on a failed growth step. */
    return s->started_workers >= required;
}
int ores_native_actor_scheduler_configure_fifo(
        OresNativeActorScheduler* s, int priority) {
    if (!s || executing == s) return 0;
    int minimum = sched_get_priority_min(SCHED_FIFO);
    int maximum = sched_get_priority_max(SCHED_FIFO);
    if (minimum < 0 || maximum < 0 || priority < minimum || priority > maximum)
        return 0;
    lock(s);
    /* Configuration is bootstrap-only. Spawning actor identities is harmless,
     * but no OS carrier or admitted work may exist yet. */
    int pristine = s->caller_state == CARRIER_THREADS
        && !s->retired && s->started_workers == 0 && s->accepted == 0 && s->outstanding == 0 && s->runnable_lanes == 0;
    if (pristine) {
        s->explicit_carrier_policy = 1;
        s->carrier_policy = SCHED_FIFO;
        s->carrier_priority = priority;
    }
    unlock(s);
    return pristine;
}
/* Bootstrap-only knobs share configure_fifo's rule: no carrier and no
 * admitted work may exist yet, so carriers read them without the lock. */
static int pristine_locked(const OresNativeActorScheduler* s) {
    return !s->retired && s->started_workers == 0
        && s->caller_state != CARRIER_CALLER_RUNNING
        && s->accepted == 0 && s->outstanding == 0 && s->runnable_lanes == 0;
}
int ores_native_actor_scheduler_configure_queue_policy(
        OresNativeActorScheduler* s, OresNativeQueuePolicy policy) {
    if (!s || executing == s || (policy != ORES_NATIVE_QUEUE_AUTO
            && policy != ORES_NATIVE_QUEUE_ROUND_ROBIN
            && policy != ORES_NATIVE_QUEUE_WORK_STEALING)) return 0;
    lock(s);
    const int ok = pristine_locked(s);
    if (ok) s->queue_policy = policy;
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_queue_policy(
        OresNativeActorScheduler* s, OresNativeQueuePolicy* out) {
    if (!s || !out) return 0;
    lock(s);
    *out = s->queue_policy;
    unlock(s);
    return 1;
}
uint64_t ores_native_actor_scheduler_stolen_turns(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    const uint64_t count = s->stolen_turns;
    unlock(s);
    return count;
}
int ores_native_actor_scheduler_configure_idle_spin(
        OresNativeActorScheduler* s, uint32_t spin_ns) {
    if (!s || executing == s || spin_ns > MAX_IDLE_SPIN_NS) return 0;
    lock(s);
    const int ok = pristine_locked(s);
    if (ok) s->idle_spin_ns = spin_ns;
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_configure_cpu_affinity(
        OresNativeActorScheduler* s, const uint32_t* cpus, size_t count) {
    if (!s || executing == s || !cpus || !count || count > MAX_CARRIERS)
        return 0;
#if defined(__linux__)
    /* Every CPU must be one this process may already run on; asking for a
     * CPU outside the cpuset would fail at pthread_create (or worse, be
     * silently widened by a container runtime). */
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) return 0;
    for (size_t i = 0; i < count; ++i)
        if (cpus[i] >= CPU_SETSIZE || !CPU_ISSET(cpus[i], &allowed)) return 0;
    lock(s);
    const int ok = s->caller_state == CARRIER_THREADS && pristine_locked(s);
    if (ok) {
        memcpy(s->cpus, cpus, count * sizeof(*cpus));
        s->cpu_count = count;
        s->cpu_affinity_configured = 1;
    }
    unlock(s);
    return ok;
#else
    /* No hard thread affinity on this OS: fail closed rather than pretend. */
    return 0;
#endif
}
int ores_native_actor_scheduler_cpu_affinity_observed(
        OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    int ok = s->cpu_affinity_configured
        && s->started_workers == s->worker_count;
    for (size_t w = 0; ok && w < s->started_workers; ++w)
        ok = s->carrier_slots[w].affinity_observed;
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_fifo_carriers_ready(
        OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    int ready = s->explicit_carrier_policy
        && s->carrier_policy == SCHED_FIFO
        && s->started_workers == s->worker_count;
    unlock(s);
    return ready;
}
int ores_native_actor_scheduler_prestart_carriers(
        OresNativeActorScheduler* s) {
    if (!s || executing == s) return 0;
    lock(s);
    /* This primitive is intentionally narrower than "prepare realtime".
     * It proves only that pthread creation has been moved before admission.
     * OS scheduling, affinity, memory residency and synchronization bounds
     * remain separate hard-RT qualification requirements. */
    int pristine = s->caller_state == CARRIER_THREADS && !s->retired
        && s->accepted == 0 && s->outstanding == 0 && s->runnable_lanes == 0;
    int ok = pristine && ensure_workers_locked(s, s->worker_count);
    /* Return only once every carrier is in its run loop, so the first
     * admission never races thread start-up and affinity has been observed. */
    while (ok && s->carriers_checked_in < s->started_workers)
        if (wait_drained_locked(s) != 0) abort();
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_prestart_realtime(
        OresNativeActorScheduler* s) {
    return ores_native_actor_scheduler_prestart_carriers(s);
}
int ores_native_actor_scheduler_all_carriers_started(
        OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    int ready = s->started_workers == s->worker_count;
    unlock(s);
    return ready;
}
int ores_native_actor_scheduler_priority_inheritance_enabled(
        OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    int enabled = s->priority_inheritance_enabled;
    for (size_t i = 0; enabled && i < s->actor_count; ++i)
        enabled = ores_execution_priority_inheritance_enabled(
            &s->actors[i].authority);
    unlock(s);
    return enabled;
}
/* This gate is for new DATA only. Already admitted continuations, cleanup,
 * and supervisor delivery use their existing settlement and lifetime gates. */
static int lane_accepts_data(const ActorLane* lane, int restricted) {
    return lane_accepts_work(lane)
        && (lane->data_health == ORES_NATIVE_HEALTH_HEALTHY
            || (restricted && lane->data_health == ORES_NATIVE_HEALTH_DEGRADED));
}

int ores_native_actor_scheduler_set_data_health(OresNativeActorScheduler* s,
        OresNativeActorRef actor, OresNativeActorHealth health) {
    if (!s || executing) return 0;
    switch (health) {
    case ORES_NATIVE_HEALTH_UNKNOWN: case ORES_NATIVE_HEALTH_HEALTHY:
    case ORES_NATIVE_HEALTH_DEGRADED: case ORES_NATIVE_HEALTH_UNHEALTHY: break;
    default: return 0;
    }
    lock(s);
    int live = !s->retired && matching(s, actor)
            && lane_accepts_work(&s->actors[actor.actor_slot]);
    if (live) s->actors[actor.actor_slot].data_health = health;
    unlock(s);
    return live;
}

static int enqueue_locked(OresNativeActorScheduler* s, size_t i, uint64_t payload,
                          int restricted) {
    if (s->retired || i >= s->actor_count
        || !s->actors[i].spawned || !lane_accepts_data(&s->actors[i], restricted)
        || s->actors[i].accepted_user_messages == UINT64_MAX
        || actor_data_occupancy(&s->actors[i]) >= s->per_actor_capacity
        || !accepted_capacity_available(s)
        || !execution_slot_available_locked(s)) {
        if (s->rejected != UINT64_MAX) s->rejected++;
        return 0;
    }
    ActorLane* a = &s->actors[i];
    const int new_lane = !a->active && !lane_has_work(a);
    if (!ensure_workers_locked(s, s->runnable_lanes + (size_t)new_lane)) {
        if (s->rejected != UINT64_MAX) ++s->rejected;
        return 0;
    }
    if (new_lane) ++s->runnable_lanes;
    /* The source-mail ordinal is minted at SUCCESSFUL enqueue, not inferred
     * from payload, carrier, or the number of completed callbacks. The pair
     * lives in parallel preallocated ring slots and cannot be reassigned by a
     * producer's Future completion or a guest-supplied token. */
    const uint64_t admitted_sequence = a->accepted_user_messages + UINT64_C(1);
    a->messages[a->tail] = payload;
    a->mail_sequences[a->tail] = admitted_sequence;
    if (++a->tail == s->per_actor_capacity) a->tail = 0;
    a->queued++;
    a->accepted_user_messages = admitted_sequence;
    s->reserved_executions++;
    s->accepted++;
    s->outstanding++;
    /* Only a lane that just became runnable needs a carrier. Mail for an
     * active or already-queued lane is picked up by whoever runs it next. */
    if (rq_sync_locked(s, i)) wake_one_locked(s);
    RQ_VALIDATE(s);
    return 1;
}
int ores_native_actor_scheduler_configure_turn_gate(
        OresNativeActorScheduler* s, OresNativePhysicalTurnGate* gate) {
    if (!s || (gate && gate->maximum == 0)) return 0;
    lock(s);
    const int ok = s->caller_state == CARRIER_THREADS && !s->retired
        && s->started_workers == 0 && s->outstanding == 0 && s->accepted == 0;
    if (ok) s->physical_turn_gate = gate;
    unlock(s);
    return ok;
}

void ores_native_actor_scheduler_signal_turn_gate(OresNativeActorScheduler* s) {
    if (!s) return;
    lock(s);
    /* Retirement still drains already admitted mail and must receive the
     * last permit-release wake rather than parking its final worker. */
    wake_all_locked(s);
    unlock(s);
}

/* Requires scheduler lock. No actor identity is consumed until the caller
 * has completed any requested physical-carrier admission barrier. */
static OresNativeActorRef spawn_locked(OresNativeActorScheduler* s, size_t i, size_t receive_limit) {
    OresNativeActorRef missing = {0, 0, 0};
    if (s->retired || i >= s->actor_count || s->actors[i].spawned
            || !receive_limit || receive_limit > s->per_actor_capacity)
        return missing;
    ActorLane* a = &s->actors[i];
#ifdef ORES_NATIVE_COVERAGE_LIFECYCLE_V1
    if (s->coverage.entries && !ores_coverage_admit_v1(&s->coverage,
            (uint64_t)i, a->authority.generation, &a->coverage_token))
        return missing;
    s->coverage_ever_spawned = 1;
#endif
    a->spawned = 1;
    a->data_health = ORES_NATIVE_HEALTH_HEALTHY;
    a->receive_limit = receive_limit;
    a->drain_receives = 0;
    /* A fresh incarnation must not inherit an older actor's cache hint. */
    a->last_carrier1 = 0;
    a->generation = a->authority.generation;
    a->allocation_domain = (OresNativeAllocationDomainRef){
        ORES_ALLOCATION_DOMAIN_ACTOR,
        s->domain,
        (uint64_t)i,
        a->generation
    };
    return (OresNativeActorRef){s->domain, (uint64_t)i, a->generation};
}

OresNativeActorRef ores_native_actor_scheduler_spawn(
    OresNativeActorScheduler* s, size_t i) {
    OresNativeActorRef missing = {0, 0, 0};
    if (!s) return missing;
    lock(s);
    OresNativeActorRef ref = spawn_locked(s, i, 1);
    unlock(s);
    return ref;
}

OresNativeActorRef ores_native_actor_scheduler_spawn_with_receive_limit(
        OresNativeActorScheduler* s, size_t i, size_t receive_limit) {
    OresNativeActorRef missing = {0, 0, 0};
    if (!s) return missing;
    lock(s);
    OresNativeActorRef ref = spawn_locked(s, i, receive_limit);
    unlock(s);
    return ref;
}

/* Java/Graal parity opt-in. First actor of a domain acquires one native
 * pthread and waits for that carrier's run-loop check-in BEFORE publishing
 * an ActorRef. Further idle actors reuse the same worker. Real runnable
 * pressure may grow the scheduler up to the configured worker_count.
 * On pthread_create failure no actor slot/generation is consumed. */
OresNativeActorRef ores_native_actor_scheduler_spawn_ready(
    OresNativeActorScheduler* s, size_t i) {
    OresNativeActorRef missing = {0, 0, 0};
    if (!s) return missing;
    lock(s);
    OresNativeActorRef ref = missing;
    if (s->caller_state == CARRIER_THREADS && !s->retired
            && i < s->actor_count && !s->actors[i].spawned
            && ensure_workers_locked(s, 1)) {
        /* pthread_create success alone is insufficient: wait until one
         * carrier has entered its actual scheduler loop. Other workers may
         * still be attaching; idle ActorRefs must not wait for all of them.
         * This is a bounded admission wait, not a host busy-spin. */
        if (s->carriers_checked_in == 0) {
            struct timespec deadline;
            if (clock_gettime(CLOCK_REALTIME, &deadline) == 0) {
                deadline.tv_sec += 30;
                while (!s->retired && s->carriers_checked_in == 0) {
                    flush_ready_signals_locked(s);
                    int rc = pthread_cond_timedwait(
                        &s->drained, &s->lock, &deadline);
                    if (rc == ETIMEDOUT) break;
                    if (rc != 0) abort();
                }
            }
        }
        /* A stalled/failed OS start cannot publish an unusable ActorRef.
         * An unready worker remains scheduler-owned for eventual check-in
         * or VM retirement; never detach or reclaim it behind its back. */
        if (!s->retired && s->carriers_checked_in != 0)
            ref = spawn_locked(s, i, 1);
    }
    unlock(s);
    return ref;
}
static OresNativeSendStatus try_send_impl(
    OresNativeActorScheduler* s, OresNativeActorRef actor, uint64_t payload,
    uint64_t* out_sequence, int restricted) {
    if (out_sequence) *out_sequence = 0;
    if (!s || (restricted && (!out_sequence || executing)))
        return ORES_NATIVE_SEND_INVALID_REF;
    lock(s);
    OresNativeSendStatus status;
    int counted_in_enqueue = 0;
    if (!matching(s, actor)) {
        status = ORES_NATIVE_SEND_INVALID_REF;
    } else {
        ActorLane* lane = &s->actors[actor.actor_slot];
        if (s->retired || lane->retired) {
            status = ORES_NATIVE_SEND_TERMINATED;
        } else if (!lane_accepts_data(lane, restricted)) {
            status = ORES_NATIVE_SEND_UNHEALTHY;
        } else if (lane->accepted_user_messages == UINT64_MAX
                || actor_data_occupancy(lane) >= s->per_actor_capacity) {
            status = ORES_NATIVE_SEND_MAILBOX_FULL;
        } else if (!accepted_capacity_available(s)
                || !execution_slot_available_locked(s)) {
            status = ORES_NATIVE_SEND_RESOURCE_EXHAUSTED;
        } else {
            /* enqueue_locked and stop() arbitrate under this same lock.
             * A successful admission precedes stop, even if processing later
             * fails; a stop that wins first is always rejected. */
            if (enqueue_locked(s, (size_t)actor.actor_slot, payload, restricted)) {
                status = ORES_NATIVE_SEND_ACCEPTED;
                /* Minted by enqueue_locked under this same scheduler lock;
                 * no callback can complete before the transport binds its
                 * descriptor to this accepted mail sequence. */
                if (out_sequence)
                    *out_sequence = lane->accepted_user_messages;
            } else {
                /* enqueue_locked already counted this rejected admission. */
                counted_in_enqueue = 1;
                status = ORES_NATIVE_SEND_RESOURCE_EXHAUSTED;
            }
        }
    }
    if (status != ORES_NATIVE_SEND_ACCEPTED && !counted_in_enqueue
        && s->rejected != UINT64_MAX)
        s->rejected++;
    unlock(s);
    return status;
}
static OresNativeTaskAdmissionStatus schedule_actor_task(
        OresNativeActorScheduler* s, OresNativeActorRef actor, uint64_t task_handle,
        int cooperation) {
    if (!s || !task_handle || !actor.scheduler_domain)
        return ORES_NATIVE_TASK_INVALID_ACTOR;
    if (!s->task_callback || !s->task_cancel_callback)
        return ORES_NATIVE_TASK_NOT_CONFIGURED;
    /* Verify the physical single-writer lease BEFORE taking scheduler lock:
     * authority inspection itself uses the lane's independent phase mutex.
     * This admits nested TASK and authenticated WAKE turns, never CONTROL
     * or a foreign Future, reactor, root Task or another actor. */
    if (executing_kind == TURN_CONTROL
            || (executing_kind != TURN_DATA && executing_kind != TURN_TASK
                    && executing_kind != TURN_COOPERATE && executing_kind != TURN_WAKE)
            || !ores_native_actor_scheduler_is_current_actor(s, actor))
        return ORES_NATIVE_TASK_FOREIGN_CARRIER;

    lock(s);
    OresNativeTaskAdmissionStatus status;
    if (!matching(s, actor)) {
        status = ORES_NATIVE_TASK_INVALID_ACTOR;
    } else {
        ActorLane* lane = &s->actors[actor.actor_slot];
        if (s->retired || lane->retired || lane->panic_fenced) {
            status = ORES_NATIVE_TASK_STOPPED;
        } else if (cooperation ? lane->cooperate_handle != 0
                              : lane->task_queued >= s->task_capacity_per_actor) {
            status = ORES_NATIVE_TASK_MAILBOX_FULL;
        } else if (!accepted_capacity_available(s)
                /* size_t: UINT64_MAX made this guard dead on 32-bit hosts */
                || s->outstanding == SIZE_MAX
                || !execution_slot_available_locked(s)) {
            status = ORES_NATIVE_TASK_RESOURCE_EXHAUSTED;
        } else {
            /* Caller currently owns the actor lane, so its scheduler already
             * has a live carrier; no new pthread, supervisor worker, or
             * inline callback is ever introduced by task admission. */
            if (cooperation) {
                lane->cooperate_handle = task_handle;
            } else {
                lane->tasks[lane->task_tail] = task_handle;
                if (++lane->task_tail == s->task_capacity_per_actor)
                    lane->task_tail = 0;
                ++lane->task_queued;
            }
            ++s->reserved_executions;
            ++s->outstanding;
            ++s->accepted;
            (void)rq_sync_locked(s, (size_t)actor.actor_slot);
            RQ_VALIDATE(s);
            status = ORES_NATIVE_TASK_ACCEPTED;
        }
    }
    unlock(s);
    return status;
}

OresNativeTaskAdmissionStatus ores_native_actor_scheduler_try_schedule_task(
        OresNativeActorScheduler* s, OresNativeActorRef actor, uint64_t task_handle) {
    return schedule_actor_task(s, actor, task_handle, 0);
}

OresNativeTaskAdmissionStatus ores_native_actor_scheduler_try_schedule_cooperation(
        OresNativeActorScheduler* s, OresNativeActorRef actor, uint64_t task_handle) {
    return schedule_actor_task(s, actor, task_handle, 1);
}

OresNativeSendStatus ores_native_actor_scheduler_try_send(
    OresNativeActorScheduler* s, OresNativeActorRef actor, uint64_t payload) {
    return try_send_impl(s, actor, payload, NULL, 0);
}
OresNativeSendStatus ores_native_actor_scheduler_try_send_receipted(
    OresNativeActorScheduler* s, OresNativeActorRef actor, uint64_t payload,
    uint64_t* out_sequence) {
    if (!out_sequence) return ORES_NATIVE_SEND_INVALID_REF;
    return try_send_impl(s, actor, payload, out_sequence, 0);
}
OresNativeSendStatus ores_native_actor_scheduler_try_send_restricted_receipted(
    OresNativeActorScheduler* s, OresNativeActorRef actor, uint64_t payload,
    uint64_t* out_sequence) {
    return try_send_impl(s, actor, payload, out_sequence, 1);
}
int ores_native_actor_scheduler_send(OresNativeActorScheduler* s,
                                     OresNativeActorRef actor, uint64_t payload) {
    return ores_native_actor_scheduler_try_send(s, actor, payload)
        == ORES_NATIVE_SEND_ACCEPTED;
}
int ores_native_actor_scheduler_submit(OresNativeActorScheduler* s,
                                       size_t i, uint64_t message) {
    if (!s) return 0;
    lock(s);
    int ok = enqueue_locked(s, i, message, 0);
    unlock(s);
    return ok;
}
/* Bind each escrow credit to the producer's exact incarnation and native
 * continuation, target generation, code image and send descriptor. A stale
 * ticket cannot reclaim a newly reused slot. Only the scheduler authorizes
 * execution when its worker claims a READY wake. */
static WakeCredit* matching_wake_locked(
        OresNativeActorScheduler* s, OresNativeWakeTicket t) {
    /* Wake mutation APIs are part of the public trusted-host ABI and may be
     * called with a scheduler opened through the legacy no-wake constructors.
     * Such schedulers deliberately have no wake table; fail closed instead of
     * dereferencing a NULL per-lane wake pointer. */
    if (!s->wake_callback || !matching(s, t.producer)
            || t.slot >= s->wake_credits_per_actor)
        return NULL;
    ActorLane* lane = &s->actors[t.producer.actor_slot];
    if (!lane->wakes) return NULL;
    WakeCredit* w = &lane->wakes[t.slot];
    const OresNativeWakeTicket* old = &w->ticket;
    if (w->state == WAKE_EMPTY || !t.slot_generation
            || w->generation != t.slot_generation
            || old->target.scheduler_domain != t.target.scheduler_domain
            || old->target.actor_slot != t.target.actor_slot
            || old->target.generation != t.target.generation
            || old->continuation_slot != t.continuation_slot
            || old->continuation_generation != t.continuation_generation
            || old->code_generation != t.code_generation
            || old->descriptor_generation != t.descriptor_generation)
        return NULL;
    return w;
}
static WakeCredit* reserve_wake_locked(
        OresNativeActorScheduler* s, OresNativeActorRef producer,
        OresNativeActorRef target, uint64_t continuation_slot,
        uint64_t continuation_generation, uint64_t code_generation,
        uint64_t descriptor_generation) {
    if (!target.scheduler_domain || !target.generation || !continuation_slot
            || !continuation_generation || !code_generation || !descriptor_generation)
        return NULL;
    int ok = !s->retired && s->wake_callback && matching(s, producer)
        && target.scheduler_domain == s->domain
        && matching(s, target) && lane_accepts_work(&s->actors[target.actor_slot])
        && lane_accepts_work(&s->actors[producer.actor_slot])
        && s->reserved_wakes < UINT64_MAX
        && accepted_capacity_available(s)
        && execution_slot_available_locked(s);
    WakeCredit* w = NULL;
    ActorLane* lane = NULL;
    if (ok) {
        lane = &s->actors[producer.actor_slot];
        for (size_t i = 0; i < s->wake_credits_per_actor; ++i) {
            if (lane->wakes[i].state == WAKE_EMPTY
                    && lane->wakes[i].generation != UINT64_MAX) {
                w = &lane->wakes[i];
                break;
            }
        }
        /* Guarantee worker availability up front, including for an actor
         * that has not yet received ordinary USER or CONTROL work.
         * This intentionally moves potentially failing pthread_create into
         * RESERVE, not the irrevocable transfer/publish path. */
        ok = w && ensure_workers_locked(s, s->worker_count);
    }
    if (ok) {
        ++w->generation;
        w->closed_join_dependency = 0;
        /* Scheduler->authority lock order. A producer thread, CONTROL or
         * WAKE callback cannot forge the original DATA-mail provenance. */
        w->originating_data_mail =
            executing == s && executing_data_mail_sequence
            && executing_actor.scheduler_domain == producer.scheduler_domain
            && executing_actor.actor_slot == producer.actor_slot
            && executing_actor.generation == producer.generation
            && ores_execution_owns_running(&lane->authority, executing_claim)
            ? executing_data_mail_sequence : 0;
        w->originating_dispatch = 0;
        w->release_source = 0;
        if (executing == s && executing_context.id.execution
                && executing_actor.scheduler_domain == producer.scheduler_domain
                && executing_actor.actor_slot == producer.actor_slot
                && executing_actor.generation == producer.generation
                && ores_execution_owns_running(&lane->authority, executing_claim)) {
            w->release_source = current_release_source();
            if (w->release_source) w->originating_dispatch = executing_context.id.execution;
        }
        const size_t slot = (size_t)(w - lane->wakes);
        w->ticket = (OresNativeWakeTicket){
            .producer = producer, .target = target,
            .slot = slot, .slot_generation = w->generation,
            .continuation_slot = continuation_slot,
            .continuation_generation = continuation_generation,
            .code_generation = code_generation,
            .descriptor_generation = descriptor_generation
        };
        w->state = WAKE_RESERVED;
        w->critical_slot1 = 0;
        w->timer = 0;
        w->io_watch = 0;
        w->io_revents = 0;
        w->channel_value = 0;
        w->channel_result = ORES_NATIVE_CHANNEL_NONE;
        w->reason = ORES_NATIVE_REASON_UNKNOWN_WAIT;
        w->published_ns = w->claimed_ns = 0;
        w->published_clock_valid = w->claimed_clock_valid = 0;
        w->data_release = (OresNativeDataReleaseObservation){0};
        w->data_release_valid = 0;
        ++s->reserved_wakes;
        ++lane->wake_live;
    }
    return ok ? w : NULL;
}

int ores_native_actor_scheduler_reserve_wake(
        OresNativeActorScheduler* s, OresNativeActorRef producer,
        OresNativeActorRef target, uint64_t continuation_slot,
        uint64_t continuation_generation, uint64_t code_generation,
        uint64_t descriptor_generation, OresNativeWakeTicket* out) {
    if (!s || !out) return 0;
    *out = (OresNativeWakeTicket){0};
    lock(s);
    WakeCredit* wake = reserve_wake_locked(s, producer, target, continuation_slot,
        continuation_generation, code_generation, descriptor_generation);
    if (wake) *out = wake->ticket;
    unlock(s);
    return wake != NULL;
}
/* Trusted bootstrap may install extra bounded continuation credits before
 * any actor incarnation exists. Existing schedulers retain their default. */
int ores_native_actor_scheduler_configure_wake_credits(OresNativeActorScheduler* s, size_t credits) {
    if (!s || credits < ORES_NATIVE_WAKE_CREDITS_PER_ACTOR || credits > 512) return 0;
    lock(s);
    int ok = s->wake_callback && !s->retired && !s->started_workers
        && s->actor_count <= SIZE_MAX / credits;
    for (size_t i = 0; ok && i < s->actor_count; ++i)
        if (s->actors[i].generation || s->actors[i].spawned || s->actors[i].wake_live) ok = 0;
    if (ok && credits != s->wake_credits_per_actor) {
        WakeCredit* slots = calloc(s->actor_count * credits, sizeof(WakeCredit));
        if (!slots) ok = 0;
        else {
            free(s->wake_slots);
            s->wake_slots = slots;
            s->wake_credits_per_actor = credits;
            for (size_t i = 0; i < s->actor_count; ++i)
                s->actors[i].wakes = slots + i * credits;
        }
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_configure_task_slots(OresNativeActorScheduler* s, size_t slots) {
    if (!s || slots < ORES_NATIVE_TASK_SLOTS_PER_ACTOR || slots > 512) return 0;
    lock(s);
    int ok = s->task_callback && !s->retired && !s->started_workers && s->actor_count <= SIZE_MAX / slots;
    for (size_t i = 0; ok && i < s->actor_count; ++i)
        if (s->actors[i].generation || s->actors[i].spawned || s->actors[i].task_queued) ok = 0;
    if (ok && slots != s->task_capacity_per_actor) {
        uint64_t* table = calloc(s->actor_count * slots, sizeof(uint64_t));
        if (!table) ok = 0;
        else {
            free(s->task_slots);
            s->task_slots = table;
            s->task_capacity_per_actor = slots;
            for (size_t i = 0; i < s->actor_count; ++i) s->actors[i].tasks = table + i * slots;
        }
    }
    unlock(s);
    return ok;
}
/* Verify a WAKE ticket was genuinely RESERVED during THIS authenticated
 * originating DATA-mail turn, not constructed from matching actor IDs or a
 * guest-supplied original-mail integer. No wake-ticket ABI change required:
 * the proof is in the scheduler-owned WakeCredit slot. */
int ores_native_actor_scheduler_current_data_issued_wake(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket,
        uint64_t expected_original_mail) {
    if (!s || !expected_original_mail) return 0;
    uint64_t authenticated_mail = 0;
    if (!ores_native_actor_scheduler_current_data_mail_sequence(
            s, ticket.producer, &authenticated_mail)
            || authenticated_mail != expected_original_mail)
        return 0;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    const int ok = w && w->state == WAKE_RESERVED
        && w->originating_data_mail == expected_original_mail
        && ores_execution_owns_running(
            &s->actors[ticket.producer.actor_slot].authority, executing_claim);
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_transfer_wake(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!s) return 0;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    int ok = w && w->state == WAKE_RESERVED && !s->retired
        && lane_accepts_work(&s->actors[ticket.producer.actor_slot]);
    /* For a same-scheduler target, transfer is the irreversible mailbox-credit
     * handoff boundary. Revalidate the target incarnation here so a STOP that
     * won after reservation cannot be converted into a fabricated admission.
     * Cross-scheduler targets are denied until a separate bridge owns admission. */
    if (ok)
        ok = ticket.target.scheduler_domain == s->domain && matching(s, ticket.target)
            && lane_accepts_work(&s->actors[ticket.target.actor_slot]);
    if (ok) w->state = WAKE_TRANSFERRED;
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_cancel_wake(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!s) return 0;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    int ok = w && w->state == WAKE_RESERVED;
    if (ok) release_wake_locked(s, (size_t)ticket.producer.actor_slot, w);
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_abort_transferred_wake(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!s) return 0;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    int ok = w && w->state == WAKE_TRANSFERRED && !w->critical_slot1
        && w != s->scalar_join.waiter;
    if (ok) release_wake_locked(s, (size_t)ticket.producer.actor_slot, w);
    unlock(s);
    return ok;
}
/* Publication core shared by explicit completions and scheduler wait sources.
 * Caller holds the lock and passes the matching TRANSFERRED credit. */
static OresNativeWakePublishStatus publish_wake_locked(
        OresNativeActorScheduler* s, WakeCredit* w, OresNativeWakeOutcome outcome) {
    const OresNativeWakeTicket ticket = w->ticket;
    if (w->timer) {
        /* The first publication wins over a still-armed deadline. */
        (void)ores_timer_wheel_cancel(s->timer_wheel, w->timer);
        w->timer = 0;
    }
    if (w->io_watch) {
        /* ...and over a still-armed readiness watch (read-with-deadline). */
        io_release_watch_locked(s, w->io_watch);
        w->io_watch = 0;
    }
    detach_channel_wait_locked(w);
    ActorLane* lane = &s->actors[ticket.producer.actor_slot];
    if (s->retired || lane->retired || lane->panic_fenced) {
        /* STOP or PANIC wins: consume the physical wake loan without executing guest
         * code. Callers must settle the owning send descriptor as failed. */
        release_wake_locked(s, (size_t)ticket.producer.actor_slot, w);
        return ORES_NATIVE_WAKE_PRODUCER_RETIRED;
    }
    /* Admission/execution identifiers were reserved before the Future could
     * suspend. Publication is an allocation-free in-memory state change. */
    if (!s->reserved_wakes || s->accepted == UINT64_MAX) abort();
    const int new_lane = !lane->active && !lane_has_work(lane);
    --s->reserved_wakes;
    const int target_retired = !matching(s, ticket.target)
        || s->actors[ticket.target.actor_slot].retired
        || s->actors[ticket.target.actor_slot].panic_fenced;
    w->outcome = target_retired ? ORES_NATIVE_WAKE_CANCELLED : outcome;
    w->published_clock_valid = observe_wake_clock(&w->published_ns);
    w->state = WAKE_READY;
    ++lane->wake_ready;
    if (new_lane) ++s->runnable_lanes;
    ++s->reserved_executions;
    ++s->accepted;
    ++s->outstanding;
    if (rq_sync_locked(s, (size_t)ticket.producer.actor_slot)) wake_one_locked(s);
    RQ_VALIDATE(s);
    return target_retired ? ORES_NATIVE_WAKE_TARGET_RETIRED : ORES_NATIVE_WAKE_PUBLISHED;
}
OresNativeWakePublishStatus ores_native_actor_scheduler_publish_wake(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket,
        OresNativeWakeOutcome outcome) {
    if (!s || (outcome != ORES_NATIVE_WAKE_READY
            && outcome != ORES_NATIVE_WAKE_CANCELLED
            && outcome != ORES_NATIVE_WAKE_FAILED))
        return ORES_NATIVE_WAKE_INVALID;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    OresNativeWakePublishStatus st = ORES_NATIVE_WAKE_INVALID;
    if (w && w->state == WAKE_TRANSFERRED && !w->critical_slot1 && w != s->scalar_join.waiter)
        st = publish_wake_locked(s, w, outcome);
    unlock(s);
    return st;
}

static void publish_scalar_join_locked(OresNativeActorScheduler* s, const ActorLane* child) {
    SchedulerScalarJoin* join = &s->scalar_join;
    if (!child->terminal_valid || !join->waiter) return;
    WakeCredit* wake = join->waiter;
    join->waiter = NULL;
    (void)publish_wake_locked(s, wake,
        join->returned ? ORES_NATIVE_WAKE_READY : ORES_NATIVE_WAKE_FAILED);
}

static int bind_scalar_join(OresNativeActorScheduler* s,
        OresNativeActorRef parent, OresNativeActorRef child, uint32_t closed_channel1) {
    if (!s) return 0;
    lock(s);
    const int ok = s->wake_callback && !s->retired && !s->accepted
        && !s->scalar_join.child.scheduler_domain && parent.actor_slot != child.actor_slot
        && matching(s, parent) && matching(s, child)
        && !s->actors[parent.actor_slot].retired && !s->actors[child.actor_slot].retired
        && (!closed_channel1 || (s->actor_count == 2 && closed_channel1 <= s->channel_count));
    if (ok) s->scalar_join = (SchedulerScalarJoin){
        .parent = parent, .child = child, .closed_channel1 = closed_channel1};
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_bind_scalar_join(OresNativeActorScheduler* s,
        OresNativeActorRef parent, OresNativeActorRef child) {
    return bind_scalar_join(s, parent, child, 0);
}

int ores_native_actor_scheduler_bind_closed_scalar_join(OresNativeActorScheduler* s,
        OresNativeActorRef parent, OresNativeActorRef child, uint32_t channel) {
    return channel != UINT32_MAX && bind_scalar_join(s, parent, child, channel + 1);
}

static int owns_scalar_join_locked(OresNativeActorScheduler* s) {
    const SchedulerScalarJoin* join = &s->scalar_join;
    return !s->retired && !join->observed && matching(s, join->parent)
        && join->parent.actor_slot == executing_actor.actor_slot
        && lane_accepts_work(&s->actors[executing_actor.actor_slot]);
}

OresNativeScalarJoinEntry ores_native_actor_scheduler_try_scalar_join(
        OresNativeActorScheduler* s, int64_t* value) {
    if (!value || !ores_native_actor_scheduler_is_current_actor(s, executing_actor))
        return ORES_NATIVE_SCALAR_JOIN_DENIED;
    lock(s);
    SchedulerScalarJoin* join = &s->scalar_join;
    OresNativeScalarJoinEntry result = ORES_NATIVE_SCALAR_JOIN_DENIED;
    if (owns_scalar_join_locked(s)) {
        if (!s->actors[join->child.actor_slot].terminal_valid) {
            result = ORES_NATIVE_SCALAR_JOIN_PENDING;
        } else if (join->returned) {
            *value = join->value;
            join->observed = join->delivered = 1;
            result = ORES_NATIVE_SCALAR_JOIN_READY;
        }
    }
    unlock(s);
    return result;
}

OresNativeJoinArmResult ores_native_actor_scheduler_arm_scalar_join_checked(OresNativeActorScheduler* s,
        OresNativeWakeTicket ticket) {
    if (!ores_native_actor_scheduler_is_current_actor(s, ticket.producer)
        || ticket.producer.scheduler_domain != ticket.target.scheduler_domain
        || ticket.producer.actor_slot != ticket.target.actor_slot
        || ticket.producer.generation != ticket.target.generation) return ORES_NATIVE_JOIN_ARM_DENIED;
    lock(s);
    SchedulerScalarJoin* join = &s->scalar_join;
    WakeCredit* wake = matching_wake_locked(s, ticket);
    OresNativeJoinArmResult result = ORES_NATIVE_JOIN_ARM_DENIED;
    if (wake && wake->state == WAKE_RESERVED && owns_scalar_join_locked(s)) {
        const ActorLane* child = &s->actors[join->child.actor_slot];
        if (join->closed_channel1 && matching(s, join->child)) {
            for (size_t i = 0; i < s->wake_credits_per_actor; ++i) {
                const WakeCredit* dependency = &child->wakes[i];
                if (dependency->state == WAKE_TRANSFERRED && dependency->channel_queue
                        && dependency->closed_join_dependency) {
                    unlock(s);
                    return ORES_NATIVE_JOIN_ARM_DEADLOCK;
                }
            }
        }
        join->observed = 1;
        join->waiter = wake;
        wake->state = WAKE_TRANSFERRED;
        wake->reason = ORES_NATIVE_REASON_TASK_JOIN;
        publish_scalar_join_locked(s, child);
        result = ORES_NATIVE_JOIN_ARMED;
    }
    unlock(s);
    return result;
}

int ores_native_actor_scheduler_arm_scalar_join(OresNativeActorScheduler* s,
        OresNativeWakeTicket ticket) {
    return ores_native_actor_scheduler_arm_scalar_join_checked(s, ticket) == ORES_NATIVE_JOIN_ARMED;
}

int ores_native_actor_scheduler_current_scalar_join(OresNativeActorScheduler* s,
        OresNativeWakeTicket ticket, int64_t* out) {
    if (!out || !ores_native_actor_scheduler_is_current_ready_wake(s, ticket)) return 0;
    lock(s);
    SchedulerScalarJoin* join = &s->scalar_join;
    WakeCredit* wake = matching_wake_locked(s, ticket);
    const int ok = wake && wake->reason == ORES_NATIVE_REASON_TASK_JOIN
        && !s->retired && lane_accepts_work(&s->actors[ticket.producer.actor_slot])
        && join->returned && !join->delivered;
    if (ok) {
        join->delivered = 1;
        *out = join->value;
    }
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_configure_critical(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    int ok = s->wake_callback && !s->critical && !s->retired && !s->accepted
        && !s->started_workers && s->caller_state != CARRIER_CALLER_RUNNING;
    if (ok) {
        s->critical = calloc(1, sizeof(*s->critical));
        ok = s->critical != NULL;
        if (ok) {
            SchedulerCritical* c = s->critical;
            c->gate = (ores_std_sync_gate){
                .metadata = ATOMIC_FLAG_INIT, .kind = ORES_STD_MUTEX, .scope_generation = s->domain
            };
        }
    }
    unlock(s);
    return ok;
}

static CriticalAdmission* find_critical_locked(SchedulerCritical* gate, uint64_t sequence) {
    for (size_t i = 0; i < ORES_STD_SYNC_CAPACITY; ++i)
        if (gate->admissions[i].permit.sequence == sequence)
            return &gate->admissions[i];
    return NULL;
}

static void notify_critical_locked(OresNativeActorScheduler* s, ores_std_sync_result* result) {
    /* Global retire visits every lane and revokes all dormant admissions. */
    if (s->retired) return;
    for (unsigned i = 0; i < result->admitted_count; ++i) {
        CriticalAdmission* a = find_critical_locked(s->critical, result->admitted[i].sequence);
        if (!a || !a->wake || a->wake->state != WAKE_TRANSFERRED
            || publish_wake_locked(s, a->wake, ORES_NATIVE_WAKE_READY) != ORES_NATIVE_WAKE_PUBLISHED)
            abort();
    }
    for (unsigned i = 0; i < result->failed_count; ++i) {
        CriticalAdmission* a = find_critical_locked(s->critical, result->failed[i].sequence);
        if (!a || !a->wake || a->wake->state != WAKE_TRANSFERRED) abort();
        WakeCredit* wake = a->wake;
        s->actors[a->actor].critical_slot1 = 0;
        wake->critical_slot1 = 0;
        *a = (CriticalAdmission){0};
        if (publish_wake_locked(s, wake, ORES_NATIVE_WAKE_FAILED) != ORES_NATIVE_WAKE_PUBLISHED)
            abort();
    }
}

static void release_critical_locked(OresNativeActorScheduler* s, size_t actor) {
    ActorLane* lane = &s->actors[actor];
    SchedulerCritical* gate = s->critical;
    CriticalAdmission* a = &gate->admissions[lane->critical_slot1 - 1];
    if (a->actor != actor || !a->permit.sequence) abort();
    if (a->execution && ores_std_end(&gate->gate, a->permit) != ORES_STD_SYNC_GRANTED)
        abort();
    ores_std_sync_result result = ores_std_release(&gate->gate, a->permit);
    /* Exhaustion can retire dormant slots while the scheduler is stopping. */
    if (result.code != ORES_STD_SYNC_GRANTED
        && !(s->retired && result.code == ORES_STD_SYNC_STALE)) abort();
    WakeCredit* wake = a->wake;
    if (wake) wake->critical_slot1 = 0;
    *a = (CriticalAdmission){0};
    lane->critical_slot1 = 0;
    notify_critical_locked(s, &result);
    if (wake && wake->state == WAKE_TRANSFERRED) release_wake_locked(s, actor, wake);
    if (wake && wake->state == WAKE_READY) wake->outcome = ORES_NATIVE_WAKE_CANCELLED;
}

static void cancel_critical_locked(OresNativeActorScheduler* s, size_t actor) {
    ActorLane* lane = &s->actors[actor];
    if (!s->critical->admissions[lane->critical_slot1 - 1].execution)
        release_critical_locked(s, actor);
}

static CriticalAdmission* request_critical_locked(
        OresNativeActorScheduler* s, WakeCredit* wake, int* granted) {
    SchedulerCritical* gate = s->critical;
    const size_t actor = (size_t)executing_actor.actor_slot;
    ActorLane* lane = &s->actors[actor];
    if (!gate || s->retired || lane->retired || lane->panic_fenced || lane->critical_slot1) return NULL;
    CriticalAdmission* a = find_critical_locked(gate, 0);
    if (!a) return NULL;
    ores_std_sync_result request = ores_std_request(&gate->gate, ORES_STD_WRITE);
    *granted = request.code == ORES_STD_SYNC_GRANTED;
    if (!*granted && request.code != ORES_STD_SYNC_QUEUED) return NULL;
    *a = (CriticalAdmission){.permit = request.ticket, .wake = wake, .actor = actor};
    lane->critical_slot1 = (uint32_t)(a - gate->admissions) + 1;
    return a;
}

OresNativeCriticalEntry ores_native_actor_scheduler_try_enter_critical(OresNativeActorScheduler* s) {
    if (!ores_native_actor_scheduler_is_current_actor(s, executing_actor))
        return ORES_NATIVE_CRITICAL_DENIED;
    lock(s);
    OresNativeCriticalEntry result = ORES_NATIVE_CRITICAL_DENIED;
    ActorLane* lane = &s->actors[executing_actor.actor_slot];
    if (s->critical && !s->retired && !lane->retired && !lane->panic_fenced && !lane->critical_slot1) {
        ores_std_sync_gate* gate = &s->critical->gate;
        if (ores_std_has_any_active(gate) || ores_std_first_waiter(gate)) {
            result = ORES_NATIVE_CRITICAL_PENDING;
        } else {
            int granted = 0;
            CriticalAdmission* a = request_critical_locked(s, NULL, &granted);
            if (a) {
                if (!granted || ores_std_start(gate, a->permit) != ORES_STD_SYNC_GRANTED) abort();
                a->execution = executing_context.id.execution;
                result = ORES_NATIVE_CRITICAL_ENTERED;
            }
        }
    }
    unlock(s);
    return result;
}

int ores_native_actor_scheduler_arm_critical(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!ores_native_actor_scheduler_is_current_actor(s, ticket.producer)
        || ticket.target.scheduler_domain != ticket.producer.scheduler_domain
        || ticket.target.actor_slot != ticket.producer.actor_slot
        || ticket.target.generation != ticket.producer.generation) return 0;
    lock(s);
    WakeCredit* wake = matching_wake_locked(s, ticket);
    int granted = 0;
    const int ok = wake && wake->state == WAKE_RESERVED
        && request_critical_locked(s, wake, &granted);
    if (ok) {
        wake->critical_slot1 = s->actors[executing_actor.actor_slot].critical_slot1;
        wake->state = WAKE_TRANSFERRED;
        wake->reason = ORES_NATIVE_REASON_LOCK_WAIT;
        if (granted && publish_wake_locked(s, wake, ORES_NATIVE_WAKE_READY) != ORES_NATIVE_WAKE_PUBLISHED)
            abort();
    }
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_claim_critical(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!ores_native_actor_scheduler_is_current_ready_wake(s, ticket)) return 0;
    lock(s);
    WakeCredit* wake = matching_wake_locked(s, ticket);
    ActorLane* lane = &s->actors[executing_actor.actor_slot];
    const int eligible = wake && wake->state == WAKE_EXECUTING && wake->critical_slot1
        && wake->critical_slot1 == lane->critical_slot1 && !lane->retired && !s->retired;
    CriticalAdmission* a = eligible ? &s->critical->admissions[wake->critical_slot1 - 1] : NULL;
    const int ok = a && a->wake == wake && !a->execution
        && ores_std_start(&s->critical->gate, a->permit) == ORES_STD_SYNC_GRANTED;
    if (ok) {
        a->execution = executing_context.id.execution;
        a->wake = NULL;
        wake->critical_slot1 = 0;
    }
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_leave_critical(OresNativeActorScheduler* s) {
    if (!ores_native_actor_scheduler_is_current_actor(s, executing_actor)) return 0;
    lock(s);
    const size_t actor = (size_t)executing_actor.actor_slot;
    const uint32_t slot = s->actors[actor].critical_slot1;
    const int ok = slot && s->critical->admissions[slot - 1].execution
        == executing_context.id.execution;
    if (ok) release_critical_locked(s, actor);
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_configure_channels(
        OresNativeActorScheduler* s, uint32_t count, uint32_t capacity) {
    enum { MAX_CHANNELS = 4096, MAX_CHANNEL_VALUES = 1 << 20 };
    if (!s || !count || count > MAX_CHANNELS || capacity > MAX_CHANNEL_VALUES / count)
        return 0;
    lock(s);
    int ok = s->wake_callback && !s->channels && !s->retired && !s->started_workers
        && s->caller_state != CARRIER_CALLER_RUNNING;
    if (ok) {
        SchedulerChannel* channels = calloc(count, sizeof(*channels));
        int64_t* storage = capacity ? calloc((size_t)count * capacity, sizeof(*storage)) : NULL;
        ok = channels && (!capacity || storage);
        if (ok) {
            for (uint32_t i = 0; i < count && capacity; ++i)
                channels[i].buffer = storage + (size_t)i * capacity;
            s->channels = channels;
            s->channel_storage = storage;
            s->channel_count = count;
            s->channel_capacity = capacity;
        } else {
            free(channels);
            free(storage);
        }
    }
    unlock(s);
    return ok;
}

static int queue_channel_wait_locked(ChannelWaitQueue* queue, WakeCredit* w) {
    enum { MAX_CHANNEL_WAITERS = 64 };
    if (queue->count == MAX_CHANNEL_WAITERS) return 0;
    w->channel_queue = queue;
    w->channel_prev = queue->tail;
    if (queue->tail) queue->tail->channel_next = w;
    else queue->head = w;
    queue->tail = w;
    ++queue->count;
    return 1;
}

static void publish_channel_locked(OresNativeActorScheduler* s, WakeCredit* w,
        OresNativeChannelWakeResult result) {
    w->channel_result = result;
    const OresNativeWakeOutcome outcome = result == ORES_NATIVE_CHANNEL_CLOSED
        ? ORES_NATIVE_WAKE_FAILED : ORES_NATIVE_WAKE_READY;
    if (publish_wake_locked(s, w, outcome) != ORES_NATIVE_WAKE_PUBLISHED)
        abort(); /* Channel tickets are live self-tickets under the same lock. */
}

static void channel_buffer_write_locked(OresNativeActorScheduler* s,
        SchedulerChannel* channel, int64_t value) {
    const uint32_t tail = (channel->head + channel->buffered) % s->channel_capacity;
    channel->buffer[tail] = value;
    ++channel->buffered;
}

/* Commit a transfer. A caller that already owns a Future credit gets a
 * completion publication. A ready direct caller reads its result here. */
static OresNativeChannelWakeResult channel_read_locked(OresNativeActorScheduler* s,
        SchedulerChannel* channel, WakeCredit* reader, int64_t* value) {
    WakeCredit* writer = channel->writers.head;
    if (channel->buffered) {
        *value = channel->buffer[channel->head];
        channel->buffer[channel->head] = 0;
        channel->head = (channel->head + 1) % s->channel_capacity;
        --channel->buffered;
        if (writer) {
            /* Give the oldest blocked writer the released cell before any
             * newer write can enter. The buffered value wins the read. */
            channel_buffer_write_locked(s, channel, writer->channel_value);
            publish_channel_locked(s, writer, ORES_NATIVE_CHANNEL_WRITTEN);
        }
        if (reader) publish_channel_locked(s, reader, ORES_NATIVE_CHANNEL_READ);
    } else if (writer) {
        *value = writer->channel_value;
        if (reader) publish_channel_locked(s, reader, ORES_NATIVE_CHANNEL_READ);
        publish_channel_locked(s, writer, ORES_NATIVE_CHANNEL_WRITTEN);
    } else if (channel->closed) {
        if (reader) publish_channel_locked(s, reader, ORES_NATIVE_CHANNEL_EOF);
        return ORES_NATIVE_CHANNEL_EOF;
    } else {
        return ORES_NATIVE_CHANNEL_NONE;
    }
    return ORES_NATIVE_CHANNEL_READ;
}

static OresNativeChannelWakeResult channel_write_locked(OresNativeActorScheduler* s,
        SchedulerChannel* channel, WakeCredit* writer, int64_t value) {
    WakeCredit* reader = channel->readers.head;
    if (channel->closed) {
        if (writer) publish_channel_locked(s, writer, ORES_NATIVE_CHANNEL_CLOSED);
        return ORES_NATIVE_CHANNEL_CLOSED;
    } else if (reader) {
        reader->channel_value = value;
        publish_channel_locked(s, reader, ORES_NATIVE_CHANNEL_READ);
    } else if (channel->buffered < s->channel_capacity) {
        channel_buffer_write_locked(s, channel, value);
    } else {
        return ORES_NATIVE_CHANNEL_NONE;
    }
    if (writer) publish_channel_locked(s, writer, ORES_NATIVE_CHANNEL_WRITTEN);
    return ORES_NATIVE_CHANNEL_WRITTEN;
}

static int arm_channel(OresNativeActorScheduler* s, uint32_t id,
        OresNativeWakeTicket ticket, int write, int64_t value) {
    if (!ores_native_actor_scheduler_is_current_actor(s, ticket.producer)
            || ticket.target.scheduler_domain != ticket.producer.scheduler_domain
            || ticket.target.actor_slot != ticket.producer.actor_slot
            || ticket.target.generation != ticket.producer.generation)
        return 0;
    lock(s);
    WakeCredit* w = id < s->channel_count ? matching_wake_locked(s, ticket) : NULL;
    int ok = w && w->state == WAKE_RESERVED && !s->retired
        && lane_accepts_work(&s->actors[ticket.producer.actor_slot]);
    if (ok) {
        w->state = WAKE_TRANSFERRED;
        w->reason = ORES_NATIVE_REASON_CHANNEL_WAIT;
        w->channel_value = value;
        SchedulerChannel* channel = &s->channels[id];
        const OresNativeChannelWakeResult result = write
            ? channel_write_locked(s, channel, w, value)
            : channel_read_locked(s, channel, w, &w->channel_value);
        if (result == ORES_NATIVE_CHANNEL_NONE) {
            ok = queue_channel_wait_locked(write ? &channel->writers : &channel->readers, w);
            if (!ok) {
                w->state = WAKE_RESERVED;
                w->reason = ORES_NATIVE_REASON_UNKNOWN_WAIT;
                w->channel_value = 0;
            }
        }
    }
    unlock(s);
    return ok;
}

OresNativeChannelWakeResult ores_native_actor_scheduler_channel_transfer_i64(
        OresNativeActorScheduler* s, uint32_t id, OresNativeActorRef actor,
        OresNativeChannelContinuation continuation, uint32_t write, int64_t input, int64_t* output) {
    if (write > 1 || (!write && !output)
        || !continuation.slot || !continuation.generation
        || !continuation.code_generation || !continuation.descriptor_generation
        || !ores_native_actor_scheduler_is_current_actor(s, actor))
        return ORES_NATIVE_CHANNEL_NONE;
    lock(s);
    OresNativeChannelWakeResult result = ORES_NATIVE_CHANNEL_NONE;
    if (id < s->channel_count && !s->retired && lane_accepts_work(&s->actors[actor.actor_slot])) {
        SchedulerChannel* channel = &s->channels[id];
        result = write ? channel_write_locked(s, channel, NULL, input)
                       : channel_read_locked(s, channel, NULL, output);
        if (result == ORES_NATIVE_CHANNEL_NONE) {
            const SchedulerScalarJoin* join = &s->scalar_join;
            const int child_depends_on_parent = join->closed_channel1 == id + 1
                && join->child.actor_slot == actor.actor_slot
                && join->child.generation == actor.generation;
            if (child_depends_on_parent && join->waiter) {
                unlock(s);
                return ORES_NATIVE_CHANNEL_DEADLOCK;
            }
            /* No counterpart can race between this miss and registration. */
            WakeCredit* wake = reserve_wake_locked(s, actor, actor, continuation.slot,
                continuation.generation, continuation.code_generation, continuation.descriptor_generation);
            if (wake) {
                if (queue_channel_wait_locked(write ? &channel->writers : &channel->readers, wake)) {
                    wake->state = WAKE_TRANSFERRED;
                    wake->reason = ORES_NATIVE_REASON_CHANNEL_WAIT;
                    wake->channel_value = input;
                    wake->closed_join_dependency = child_depends_on_parent;
                    result = ORES_NATIVE_CHANNEL_PARKED;
                } else {
                    release_wake_locked(s, (size_t)actor.actor_slot, wake);
                }
            }
        }
    }
    unlock(s);
    return result;
}

int ores_native_actor_scheduler_arm_channel_read(
        OresNativeActorScheduler* s, uint32_t id, OresNativeWakeTicket ticket) {
    return arm_channel(s, id, ticket, 0, 0);
}

int ores_native_actor_scheduler_arm_channel_write(
        OresNativeActorScheduler* s, uint32_t id, OresNativeWakeTicket ticket, int64_t value) {
    return arm_channel(s, id, ticket, 1, value);
}

int ores_native_actor_scheduler_cancel_channel_wait(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!s) return 0;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    const int ok = w && w->channel_queue != NULL;
    if (ok) (void)publish_wake_locked(s, w, ORES_NATIVE_WAKE_CANCELLED);
    unlock(s);
    return ok;
}

static void close_channel_locked(OresNativeActorScheduler* s, SchedulerChannel* channel) {
    channel->closed = 1;
    while (channel->writers.head)
        publish_channel_locked(s, channel->writers.head, ORES_NATIVE_CHANNEL_CLOSED);
    /* Only an empty ring has waiting readers. Buffered values remain readable. */
    while (channel->readers.head)
        publish_channel_locked(s, channel->readers.head, ORES_NATIVE_CHANNEL_EOF);
}

int ores_native_actor_scheduler_close_channel(OresNativeActorScheduler* s, uint32_t id) {
    if (!s) return 0;
    lock(s);
    SchedulerChannel* channel = id < s->channel_count ? &s->channels[id] : NULL;
    const int ok = channel && !channel->closed && !channel->close_pending && !s->retired;
    if (ok) close_channel_locked(s, channel);
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_close_channel_on_turn_exit(OresNativeActorScheduler* s, uint32_t id) {
    if (!ores_native_actor_scheduler_is_current_actor(s, executing_actor)) return 0;
    lock(s);
    ActorLane* lane = &s->actors[executing_actor.actor_slot];
    SchedulerChannel* channel = id < s->channel_count ? &s->channels[id] : NULL;
    const int ok = channel && !channel->closed && !channel->close_pending
        && !lane->closing_channel1 && !lane->retired && !s->retired;
    if (ok) {
        lane->closing_channel1 = id + 1;
        channel->close_pending = 1;
    }
    unlock(s);
    return ok;
}

OresNativeChannelWakeResult ores_native_actor_scheduler_current_channel_result(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket, int64_t* out_value) {
    if (!ores_native_actor_scheduler_is_current_wake(s, ticket))
        return ORES_NATIVE_CHANNEL_NONE;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    const OresNativeChannelWakeResult result = w ? w->channel_result : ORES_NATIVE_CHANNEL_NONE;
    if (result == ORES_NATIVE_CHANNEL_READ && out_value) *out_value = w->channel_value;
    unlock(s);
    return result;
}
/* ---- TIMERS phase (contracts/v1/TIMER_ENGINE_V1.md) ------------------- */
static uint64_t timer_now_locked(const OresNativeActorScheduler* s) {
    const uint64_t t = monotonic_ns();
    return t > s->timer_origin ? t - s->timer_origin : 0;
}
/* Publish every due timer's wake as READY on its producer's actor lane.
 * Bounded per call; never runs guest code. Returns wakes published. */
static size_t poll_timers_locked(OresNativeActorScheduler* s) {
    if (!s->timer_wheel || !s->timer_wheel->size) return 0;
    const uint64_t now = timer_now_locked(s);
    if (now < s->timer_next) return 0;
    OresTimerExpired due[32];
    size_t published = 0, n, rounds = 0;
    while (rounds++ < 8 && (n = ores_timer_wheel_poll(s->timer_wheel, now, due, 32)) > 0) {
        for (size_t k = 0; k < n; ++k) {
            const uint64_t slot = due[k].payload / s->wake_credits_per_actor;
            const uint64_t credit = due[k].payload % s->wake_credits_per_actor;
            if (slot >= s->actor_count || !s->actors[slot].wakes) abort();
            WakeCredit* w = &s->actors[slot].wakes[credit];
            if (w->timer != due[k].handle || w->state != WAKE_TRANSFERRED) abort();
            w->timer = 0;
            ++s->timers_fired;
            w->periodic_timer_won = w->periodic_period != 0;
            (void)publish_wake_locked(s, w, ORES_NATIVE_WAKE_READY);
            ++published;
        }
    }
    s->timer_next = ores_timer_wheel_next_deadline_ns(s->timer_wheel);
    return published;
}
/* Keeper park: wait on timer_cv until the next deadline or a signal. */
static void timer_keeper_wait_locked(OresNativeActorScheduler* s, uint64_t wait_ns) {
    flush_ready_signals_locked(s);
#if defined(__APPLE__)
    struct timespec rel = { (time_t)(wait_ns / 1000000000ull), (long)(wait_ns % 1000000000ull) };
    const int rc = pthread_cond_timedwait_relative_np(&s->timer_cv, &s->lock, &rel);
#else
    uint64_t abs_ns = monotonic_ns();
    abs_ns = wait_ns > UINT64_MAX - abs_ns ? UINT64_MAX : abs_ns + wait_ns;
    struct timespec ts = { (time_t)(abs_ns / 1000000000ull), (long)(abs_ns % 1000000000ull) };
    const int rc = pthread_cond_timedwait(&s->timer_cv, &s->lock, &ts);
#endif
    if (rc != 0 && rc != ETIMEDOUT) abort();
}
/* Caller holds the scheduler lock. Publish the wheel only after both
 * storage and timer condition variable initialization succeed. */
static int init_timer_condition_locked(OresNativeActorScheduler* s) {
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) return 0;
#if !defined(__APPLE__)
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) != 0) {
        pthread_condattr_destroy(&attr);
        return 0;
    }
#endif
    const int ok = pthread_cond_init(&s->timer_cv, &attr) == 0;
    pthread_condattr_destroy(&attr);
    return ok;
}
static void publish_timer_wheel_locked(OresNativeActorScheduler* s,
                                       OresTimerWheel* wheel, int owns_wheel) {
    s->timer_origin = monotonic_ns();
    s->timer_next = UINT64_MAX;
    s->timer_wait_until = UINT64_MAX;
    s->timer_wheel_owned = owns_wheel;
    s->timer_wheel = wheel;
}
int ores_native_actor_scheduler_configure_timers(
        OresNativeActorScheduler* s, uint32_t capacity) {
    if (!s || !capacity || capacity > UINT32_MAX / 2) return 0;
    lock(s);
    int ok = !s->timer_wheel && !s->retired && s->wake_callback;
    OresTimerWheel* wheel = NULL;
    if (ok) {
        wheel = (OresTimerWheel*)malloc(sizeof(*wheel));
        ok = wheel && ores_timer_wheel_init(wheel, capacity, 1000000ull, 0);
    }
    if (ok && !init_timer_condition_locked(s)) {
        ores_timer_wheel_destroy(wheel);
        ok = 0;
    }
    if (ok) publish_timer_wheel_locked(s, wheel, 1);
    else free(wheel);
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_configure_timers_with_storage(
        OresNativeActorScheduler* s, OresTimerWheel* wheel,
        const OresTimerWheelStorage* storage) {
    if (!s || !wheel || !storage) return 0;
    lock(s);
    int ok = !s->timer_wheel && !s->retired && s->wake_callback;
    if (ok) ok = init_timer_condition_locked(s);
    if (ok && !ores_timer_wheel_init_with_storage(wheel, *storage, 1000000ull, 0)) {
        if (pthread_cond_destroy(&s->timer_cv) != 0) abort();
        ok = 0;
    }
    if (ok) publish_timer_wheel_locked(s, wheel, 0);
    unlock(s);
    return ok;
}
/* Caller holds scheduler lock; same wake ownership and keeper signalling
 * for relative and phase-locked timers. */
static int arm_timer_at_locked(OresNativeActorScheduler* s,
        OresNativeWakeTicket ticket, WakeCredit* w, uint64_t deadline) {
    const uint64_t payload = ticket.producer.actor_slot * s->wake_credits_per_actor
        + ticket.slot;
    w->timer = ores_timer_wheel_arm(s->timer_wheel, deadline, payload);
    if (!w->timer) return 0;
    if (w->reason == ORES_NATIVE_REASON_UNKNOWN_WAIT)
        w->reason = ORES_NATIVE_REASON_TIMER_WAIT;
    if (deadline < s->timer_next) s->timer_next = deadline;
    atomic_fetch_add_explicit(&s->work_epoch, 1, memory_order_release);
    if (s->timer_keeper_waiting) {
        if (deadline < s->timer_wait_until) keeper_signal_locked(s);
    } else {
        call_keeper_locked(s);
    }
    return 1;
}
static WakeCredit* armable_timer_locked(OresNativeActorScheduler* s,
        OresNativeWakeTicket ticket) {
    WakeCredit* w = s->timer_wheel ? matching_wake_locked(s, ticket) : NULL;
    return w && w->state == WAKE_TRANSFERRED && !w->timer && !w->critical_slot1 && !s->retired
        && w != s->scalar_join.waiter
        && lane_accepts_work(&s->actors[ticket.producer.actor_slot]) ? w : NULL;
}
int ores_native_actor_scheduler_arm_wake_timer(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket, uint64_t delay_ns) {
    if (!s) return 0;
    lock(s);
    WakeCredit* w = armable_timer_locked(s, ticket);
    int ok = 0;
    if (w) {
        const uint64_t now = timer_now_locked(s);
        /* UINT64_MAX is the no-deadline sentinel. Reject an unrepresentable
         * relative expiry while the caller still owns the transferred ticket. */
        if (now < UINT64_MAX && delay_ns < UINT64_MAX - now)
            ok = arm_timer_at_locked(s, ticket, w, now + delay_ns);
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_timer_clock(
        OresNativeActorScheduler* s, uint64_t* out_ns) {
    if (!s || !out_ns) return 0;
    lock(s);
    int ok = 0;
    if (s->timer_wheel && !s->retired) {
        const uint64_t now = timer_now_locked(s);
        if (now <= (uint64_t)INT64_MAX) {
            *out_ns = now;
            ok = 1;
        }
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_arm_periodic_wake(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket,
        uint64_t epoch_ns, uint64_t period_ns, uint64_t last_index,
        uint64_t* out_index, uint64_t* out_skipped) {
    if (!s || !out_index || !out_skipped || out_index == out_skipped) return 0;
    lock(s);
    WakeCredit* w = armable_timer_locked(s, ticket);
    OresNativePeriodicRelease release;
    int ok = w && ores_native_periodic_next(epoch_ns, period_ns, last_index,
        timer_now_locked(s), &release);
    if (ok) {
        ok = arm_timer_at_locked(s, ticket, w, release.release_ns);
        if (ok) {
            w->periodic_epoch = epoch_ns;
            w->periodic_period = period_ns;
            w->periodic_last = last_index;
            w->periodic_deadline = release.release_ns;
            *out_index = release.index;
            *out_skipped = release.skipped;
        }
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_current_periodic_release(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket,
        uint64_t* out_index, uint64_t* out_skipped) {
    if (!s || !out_index || !out_skipped || out_index == out_skipped
            || !ores_native_actor_scheduler_is_current_ready_wake(s, ticket)) return 0;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    OresNativePeriodicRelease release;
    int ok = 0;
    if (w && w->state == WAKE_EXECUTING && w->periodic_timer_won
            && w->claimed_clock_valid && w->claimed_ns >= s->timer_origin) {
        const uint64_t now = w->claimed_ns - s->timer_origin;
        ok = now >= w->periodic_deadline
            && ores_native_periodic_next(w->periodic_epoch, w->periodic_period,
                    w->periodic_last, now, &release)
            && release.release_ns <= now;
        if (ok) {
            *out_index = release.index;
            *out_skipped = release.skipped;
        }
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_cancel_wake_timer(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!s) return 0;
    lock(s);
    WakeCredit* w = s->timer_wheel ? matching_wake_locked(s, ticket) : NULL;
    int ok = w && w->state == WAKE_TRANSFERRED && w->timer
        && ores_timer_wheel_cancel(s->timer_wheel, w->timer);
    if (ok) {
        /* Exactly one terminal outcome: the deadline lost the race, so the
         * continuation observes CANCELLED on its own actor lane. */
        w->timer = 0;
        ++s->timers_cancelled;
        (void)publish_wake_locked(s, w, ORES_NATIVE_WAKE_CANCELLED);
    }
    unlock(s);
    return ok;
}
size_t ores_native_actor_scheduler_mailbox_capacity(const OresNativeActorScheduler* s) {
    return s ? s->per_actor_capacity : 0;
}
size_t ores_native_actor_scheduler_pending_timers(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    size_t n = s->timer_wheel ? s->timer_wheel->size : 0;
    unlock(s);
    return n;
}
uint64_t ores_native_actor_scheduler_timers_fired(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    uint64_t n = s->timers_fired;
    unlock(s);
    return n;
}
/* Wake the parked keeper: the poller's wake source when I/O is enabled,
 * otherwise the timer condition variable. Caller holds the lock. */
static void keeper_signal_locked(OresNativeActorScheduler* s) {
    if (!s->io_enabled) {
        if (pthread_cond_signal(&s->timer_cv) != 0) abort();
        return;
    }
#if defined(ORES_SCHED_IO_EPOLL)
    const uint64_t one = 1;
    /* EAGAIN means the counter is saturated: a wakeup is already pending. */
    if (write(s->io_wake_fd, &one, sizeof(one)) < 0 && errno != EAGAIN) abort();
#elif defined(ORES_SCHED_IO_KQUEUE)
    struct kevent ev;
    EV_SET(&ev, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    if (kevent(s->io_poll_fd, &ev, 1, NULL, 0, NULL) < 0) abort();
#endif
}

/* ---- I/O PARK (contracts/v1/CONTROL_LOOP_V1.md) ------------------------ */
#define IO_WAKE_TOKEN UINT64_MAX
#define IO_POLL_INTERVAL_NS UINT64_C(250000) /* busy carriers: 4 kHz max */
#define IO_BATCH 32
typedef struct { uint64_t token; uint32_t revents; } IoEvent;

static uint64_t io_token(const OresNativeActorScheduler* s, uint32_t i) {
    return ((uint64_t)s->io_generation[i] << 32) | (uint64_t)(i + 1);
}

/* Kernel registration (one-shot). Returns 1 on success. */
static int io_register(OresNativeActorScheduler* s, int fd, uint32_t events, uint64_t token) {
#if defined(ORES_SCHED_IO_EPOLL)
    struct epoll_event ev = {0};
    ev.events = EPOLLONESHOT | EPOLLRDHUP
        | ((events & ORES_NATIVE_IO_READABLE) ? EPOLLIN : 0)
        | ((events & ORES_NATIVE_IO_WRITABLE) ? EPOLLOUT : 0);
    ev.data.u64 = token;
    /* A descriptor whose last wait was delivered is still known, but off. Closing
     * it makes the kernel forget it, and then it has to be added again. */
    return epoll_ctl(s->io_poll_fd, EPOLL_CTL_MOD, fd, &ev) == 0
        || (errno == ENOENT && epoll_ctl(s->io_poll_fd, EPOLL_CTL_ADD, fd, &ev) == 0);
#elif defined(ORES_SCHED_IO_KQUEUE)
    struct kevent ev[2];
    int n = 0;
    if (events & ORES_NATIVE_IO_READABLE) {
        EV_SET(&ev[n], (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, (void*)(uintptr_t)token);
        ++n;
    }
    if (events & ORES_NATIVE_IO_WRITABLE) {
        EV_SET(&ev[n], (uintptr_t)fd, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, (void*)(uintptr_t)token);
        ++n;
    }
    return kevent(s->io_poll_fd, ev, n, NULL, 0, NULL) == 0;
#else
    (void)s; (void)fd; (void)events; (void)token;
    return 0;
#endif
}

static void io_deregister(OresNativeActorScheduler* s, int fd, uint32_t events) {
#if defined(ORES_SCHED_IO_EPOLL)
    (void)events;
    (void)epoll_ctl(s->io_poll_fd, EPOLL_CTL_DEL, fd, NULL);
#elif defined(ORES_SCHED_IO_KQUEUE)
    /* A fired one-shot filter is already gone (ENOENT); delete each filter
     * separately so one missing filter cannot keep the other registered. */
    struct kevent ev;
    if (events & ORES_NATIVE_IO_READABLE) {
        EV_SET(&ev, (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        (void)kevent(s->io_poll_fd, &ev, 1, NULL, 0, NULL);
    }
    if (events & ORES_NATIVE_IO_WRITABLE) {
        EV_SET(&ev, (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
        (void)kevent(s->io_poll_fd, &ev, 1, NULL, 0, NULL);
    }
#else
    (void)s; (void)fd; (void)events;
#endif
}

/* Wait for readiness: timeout_ns 0 = nonblocking, UINT64_MAX = no timeout.
 * Never called with a timeout while holding the scheduler lock. */
static int io_wait(OresNativeActorScheduler* s, IoEvent* out, int max, uint64_t timeout_ns) {
#if defined(ORES_SCHED_IO_EPOLL)
    struct epoll_event evs[IO_BATCH];
    if (max > IO_BATCH) max = IO_BATCH;
    int ms = -1;
    if (timeout_ns != UINT64_MAX) {
        const uint64_t up = (timeout_ns + 999999u) / 1000000u; /* never early */
        ms = up > (uint64_t)INT_MAX ? INT_MAX : (int)up;
    }
    int n = epoll_wait(s->io_poll_fd, evs, max, ms);
    if (n < 0) { if (errno == EINTR) return 0; abort(); }
    for (int i = 0; i < n; ++i) {
        uint32_t r = 0, e = evs[i].events;
        if (e & EPOLLIN) r |= ORES_NATIVE_IO_READABLE;
        if (e & EPOLLOUT) r |= ORES_NATIVE_IO_WRITABLE;
        if (e & EPOLLERR) r |= ORES_NATIVE_IO_ERROR;
        if (e & (EPOLLHUP | EPOLLRDHUP)) r |= ORES_NATIVE_IO_HANGUP;
        out[i] = (IoEvent){ evs[i].data.u64, r };
    }
    return n;
#elif defined(ORES_SCHED_IO_KQUEUE)
    struct kevent evs[IO_BATCH];
    if (max > IO_BATCH) max = IO_BATCH;
    struct timespec ts, *tp = NULL;
    if (timeout_ns != UINT64_MAX) {
        ts.tv_sec = (time_t)(timeout_ns / 1000000000u);
        ts.tv_nsec = (long)(timeout_ns % 1000000000u);
        tp = &ts;
    }
    int n = kevent(s->io_poll_fd, NULL, 0, evs, max, tp);
    if (n < 0) { if (errno == EINTR) return 0; abort(); }
    for (int i = 0; i < n; ++i) {
        if (evs[i].filter == EVFILT_USER) { out[i] = (IoEvent){ IO_WAKE_TOKEN, 0 }; continue; }
        uint32_t r = evs[i].filter == EVFILT_READ ? ORES_NATIVE_IO_READABLE : ORES_NATIVE_IO_WRITABLE;
        if (evs[i].flags & EV_ERROR) r |= ORES_NATIVE_IO_ERROR;
        if (evs[i].flags & EV_EOF) r |= ORES_NATIVE_IO_HANGUP;
        out[i] = (IoEvent){ (uint64_t)(uintptr_t)evs[i].udata, r };
    }
    return n;
#else
    (void)s; (void)out; (void)max; (void)timeout_ns;
    return 0;
#endif
}

static void io_drain_wake(OresNativeActorScheduler* s) {
#if defined(ORES_SCHED_IO_EPOLL)
    uint64_t v;
    while (read(s->io_wake_fd, &v, sizeof(v)) == (ssize_t)sizeof(v)) { }
#else
    (void)s; /* EVFILT_USER is EV_CLEAR: retrieval resets it */
#endif
}

static int io_is_watched_locked(const OresNativeActorScheduler* s, int fd) {
    const size_t word = (size_t)fd / 64;
    return word < s->io_watched_words && (s->io_watched[word] >> ((unsigned)fd % 64) & 1);
}
static int io_reserve_watched_locked(OresNativeActorScheduler* s, int fd) {
    const size_t need = (size_t)fd / 64 + 1;
    if (need <= s->io_watched_words) return 1;
    const size_t words = need > 2 * s->io_watched_words ? need : 2 * s->io_watched_words;
    uint64_t* grown = (uint64_t*)realloc(s->io_watched, words * sizeof *grown);
    if (!grown) return 0;
    memset(grown + s->io_watched_words, 0, (words - s->io_watched_words) * sizeof *grown);
    s->io_watched = grown;
    s->io_watched_words = words;
    return 1;
}
/* Free a watch slot. fired: the kernel delivered this one-shot wait, so it is
 * off already. Only a kqueue wait for both directions can have a filter left. */
static void io_free_watch_locked(OresNativeActorScheduler* s, uint32_t watch1, int fired) {
    const uint32_t i = watch1 - 1;
    if (!s->io_enabled || watch1 == 0 || i >= s->io_capacity || s->io_fd[i] < 0) abort();
#if defined(ORES_SCHED_IO_KQUEUE)
    fired = fired && (s->io_events[i] & (s->io_events[i] - 1)) == 0;
#endif
    if (!fired) io_deregister(s, s->io_fd[i], s->io_events[i]);
    s->io_watched[(size_t)s->io_fd[i] / 64] &= ~(UINT64_C(1) << ((unsigned)s->io_fd[i] % 64));
    s->io_fd[i] = -1;
    if (++s->io_generation[i] == 0) s->io_generation[i] = 1;
    s->io_next[i] = s->io_free;
    s->io_free = (int32_t)i;
    --s->io_armed;
}
static void io_release_watch_locked(OresNativeActorScheduler* s, uint32_t watch1) {
    io_free_watch_locked(s, watch1, 0);
}

/* Turn kernel readiness into READY wakes on the owning actor lanes. A token
 * whose slot was cancelled or reused (generation mismatch) is ignored, so a
 * cancel that wins the lock always wins over an event already dequeued. */
static size_t io_deliver_locked(OresNativeActorScheduler* s, const IoEvent* ev, int n) {
    size_t delivered = 0;
    for (int k = 0; k < n; ++k) {
        if (ev[k].token == IO_WAKE_TOKEN) continue;
        const uint64_t low = ev[k].token & 0xffffffffu;
        if (low == 0 || low > s->io_capacity) continue;
        const uint32_t i = (uint32_t)(low - 1);
        if (s->io_fd[i] < 0 || s->io_generation[i] != (uint32_t)(ev[k].token >> 32)) continue;
        WakeCredit* w = &s->actors[s->io_owner_slot[i]].wakes[s->io_owner_credit[i]];
        if (w->io_watch != i + 1 || w->state != WAKE_TRANSFERRED) abort();
        w->io_revents = ev[k].revents;
        io_free_watch_locked(s, w->io_watch, 1);
        w->io_watch = 0;
        ++s->io_delivered;
        (void)publish_wake_locked(s, w, ORES_NATIVE_WAKE_READY);
        ++delivered;
    }
    return delivered;
}

static size_t poll_io_nonblocking_locked(OresNativeActorScheduler* s, uint64_t* polls) {
    /* The parked keeper owns the poller even while outside the scheduler
     * lock. Only take the nonblocking poll role when that lease is free: a
     * second reader could also take the keeper's signal (EV_CLEAR). */
    if (s->timer_keeper_waiting || s->io_polling) return 0;
    const uint64_t now = timer_now_locked(s);
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    /* Virtual time stands still inside a turn. */
    if (!s->schedule_controlled)
#endif
    if (now - s->io_last_poll < IO_POLL_INTERVAL_NS) return 0;
    s->io_last_poll = now;
    if (polls) ++*polls;
    IoEvent ev[IO_BATCH];
#if defined(ORES_SCHED_IO_EPOLL)
    /* The other carriers need not wait for this system call. The keeper's signal
     * is level-triggered and only the keeper drains it, so a carrier that becomes
     * the keeper meanwhile still sees it. Delivery checks each token again. */
    s->io_polling = 1;
    unlock(s);
    const int n = io_wait(s, ev, IO_BATCH, 0);
    lock(s);
    s->io_polling = 0;
#else
    const int n = io_wait(s, ev, IO_BATCH, 0);
#endif
    return n > 0 ? io_deliver_locked(s, ev, n) : 0;
}

/* Keeper park: drop the scheduler lock, block in the poller until readiness,
 * the next deadline, or a keeper signal, then deliver under the lock. The
 * caller set timer_keeper_waiting before calling; a signal sent after that
 * stays pending in the wake source, so it cannot be lost. */
static void io_keeper_park_locked(OresNativeActorScheduler* s, uint64_t wait_ns) {
    IoEvent ev[IO_BATCH];
    unlock(s);
    const int n = io_wait(s, ev, IO_BATCH, wait_ns);
    lock(s);
    s->timer_keeper_waiting = 0;
    io_drain_wake(s);
    s->io_last_poll = timer_now_locked(s);
    if (n > 0) (void)io_deliver_locked(s, ev, n);
}

int ores_native_actor_scheduler_configure_io(
        OresNativeActorScheduler* s, uint32_t capacity) {
#if !defined(ORES_SCHED_IO_EPOLL) && !defined(ORES_SCHED_IO_KQUEUE)
    (void)s; (void)capacity;
    return 0;
#else
    if (!s || !capacity || capacity > (UINT32_MAX >> 1)) return 0;
    lock(s);
    int ok = !s->io_enabled && !s->retired && s->wake_callback;
    int poll_fd = -1, wake_fd = -1;
    int32_t* next = NULL; int* fds = NULL; uint32_t *gen = NULL, *events = NULL, *slot = NULL, *credit = NULL;
    if (ok) {
        next = calloc(capacity, sizeof(*next));
        fds = calloc(capacity, sizeof(*fds));
        gen = calloc(capacity, sizeof(*gen));
        events = calloc(capacity, sizeof(*events));
        slot = calloc(capacity, sizeof(*slot));
        credit = calloc(capacity, sizeof(*credit));
        ok = next && fds && gen && events && slot && credit;
    }
#if defined(ORES_SCHED_IO_EPOLL)
    if (ok) ok = (poll_fd = epoll_create1(EPOLL_CLOEXEC)) >= 0;
    if (ok) ok = (wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) >= 0;
    if (ok) {
        struct epoll_event ev = {0};
        ev.events = EPOLLIN; /* level-triggered: pending until drained */
        ev.data.u64 = IO_WAKE_TOKEN;
        ok = epoll_ctl(poll_fd, EPOLL_CTL_ADD, wake_fd, &ev) == 0;
    }
#else
    if (ok) ok = (poll_fd = kqueue()) >= 0;
    if (ok) {
        (void)fcntl(poll_fd, F_SETFD, FD_CLOEXEC);
        struct kevent ev;
        EV_SET(&ev, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
        ok = kevent(poll_fd, &ev, 1, NULL, 0, NULL) == 0;
    }
#endif
    if (ok) {
        s->io_free = -1;
        for (int64_t i = (int64_t)capacity - 1; i >= 0; --i) {
            fds[i] = -1; gen[i] = 1; next[i] = s->io_free; s->io_free = (int32_t)i;
        }
        s->io_next = next; s->io_fd = fds; s->io_generation = gen;
        s->io_events = events; s->io_owner_slot = slot; s->io_owner_credit = credit;
        s->io_capacity = capacity;
        s->io_poll_fd = poll_fd;
        s->io_wake_fd = wake_fd;
        if (!s->timer_origin) s->timer_origin = monotonic_ns();
        if (!s->timer_wheel) s->timer_wait_until = UINT64_MAX;
        /* An existing timer keeper may still be parked on timer_cv. Wake
         * it before switching subsequent signals to the kernel poller. */
        if (s->timer_keeper_waiting) keeper_signal_locked(s);
        s->io_enabled = 1;
    } else {
        if (poll_fd >= 0) close(poll_fd);
        if (wake_fd >= 0) close(wake_fd);
        free(next); free(fds); free(gen); free(events); free(slot); free(credit);
    }
    unlock(s);
    return ok;
#endif
}

static int arm_io_request(OresNativeActorScheduler* s, OresNativeWakeTicket ticket,
        int fd, uint32_t events, int any_mode, int timed, uint64_t delay_ns) {
    if (!s || fd < 0 || !(events & (ORES_NATIVE_IO_READABLE | ORES_NATIVE_IO_WRITABLE))
            || (events & ~(uint32_t)(ORES_NATIVE_IO_READABLE | ORES_NATIVE_IO_WRITABLE)))
        return 0;
    /* Readiness may be stale by dispatch time. Never arm a descriptor whose
     * retry can park the actor, or change flags shared with its owner. A pure
     * observer performs no retry, so its descriptor may be blocking, and an
     * owned socket was opened nonblocking. The kernel refuses a closed one. */
    if (!any_mode) {
        const int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || !(flags & O_NONBLOCK)) return 0;
    }
    lock(s);
    WakeCredit* w = s->io_enabled ? matching_wake_locked(s, ticket) : NULL;
    int ok = w && w->state == WAKE_TRANSFERRED && !w->io_watch && !w->channel_queue
        && !w->critical_slot1 && w != s->scalar_join.waiter && !s->retired
        && lane_accepts_work(&s->actors[ticket.producer.actor_slot]) && s->io_free >= 0;
    uint64_t deadline = 0;
    if (ok && timed) {
        const uint64_t now = timer_now_locked(s);
        ok = armable_timer_locked(s, ticket) == w && delay_ns < UINT64_MAX - now;
        if (ok) deadline = now + delay_ns;
    }
    /* One watch per descriptor: kqueue would silently merge a second filter
     * registration, so reject duplicates on every platform. */
    if (ok && (io_is_watched_locked(s, fd) || !io_reserve_watched_locked(s, fd))) ok = 0;
    if (ok) {
        const uint32_t i = (uint32_t)s->io_free;
        const uint64_t token = io_token(s, i);
#if defined(ORES_SCHED_IO_EPOLL)
        /* Within the producer's own turn nothing else can wait for fd before that
         * turn ends, so the system call can follow the critical section. */
        const int later = executing == s && executing_actor.scheduler_domain == s->domain
            && executing_actor.actor_slot == ticket.producer.actor_slot
            && executing_actor.generation == ticket.producer.generation;
#else
        const int later = 0;
#endif
        if (later || io_register(s, fd, events, token)) {
            s->io_free = s->io_next[i];
            s->io_fd[i] = fd;
            s->io_watched[(size_t)fd / 64] |= UINT64_C(1) << ((unsigned)fd % 64);
            s->io_events[i] = events;
            s->io_owner_slot[i] = (uint32_t)ticket.producer.actor_slot;
            s->io_owner_credit[i] = (uint32_t)ticket.slot;
            ++s->io_armed;
            /* A keeper may already have dequeued readiness. Roll back
             * through normal release to invalidate its generation token. */
            if (timed && !arm_timer_at_locked(s, ticket, w, deadline)) {
                io_release_watch_locked(s, i + 1);
                unlock(s);
                return 0;
            }
            w->io_watch = i + 1;
            w->io_revents = 0;
            w->reason = ORES_NATIVE_REASON_IO_WAIT;
            atomic_fetch_add_explicit(&s->work_epoch, 1, memory_order_release);
            /* A parked keeper already watches the new descriptor (kernel
             * interest sets apply to in-progress waits). Without a keeper,
             * promote an idle carrier. */
            call_keeper_locked(s);
            if (later) {
                unlock(s);
                /* A deadline or cancel may already have released the watch. Its
                 * generation has then moved on, and this one-shot event is ignored. */
                if (io_register(s, fd, events, token)) return 1;
                lock(s);
                if (s->io_fd[i] != fd || io_token(s, i) != token) {
                    unlock(s);
                    return 1; /* the other outcome has the ticket */
                }
                io_release_watch_locked(s, i + 1);
                w->io_watch = 0;
                w->reason = ORES_NATIVE_REASON_UNKNOWN_WAIT;
                if (w->timer) {
                    (void)ores_timer_wheel_cancel(s->timer_wheel, w->timer);
                    w->timer = 0;
                }
                ok = 0;
            }
        } else {
#if defined(ORES_SCHED_IO_KQUEUE)
            /* A failed changelist can still have installed one filter. */
            io_deregister(s, fd, events);
            if (++s->io_generation[i] == 0) s->io_generation[i] = 1;
#endif
            ok = 0;
        }
    }
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_arm_wake_io(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket, int fd, uint32_t events) {
    return arm_io_request(s, ticket, fd, events, 0, 0, 0);
}

int ores_native_actor_scheduler_arm_wake_io_observe(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket, int fd, uint32_t events) {
    return arm_io_request(s, ticket, fd, events, 1, 0, 0);
}

int ores_native_actor_scheduler_arm_wake_io_timeout(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket, int fd, uint32_t events,
        uint64_t delay_ns) {
    return arm_io_request(s, ticket, fd, events, 0, 1, delay_ns);
}

int ores_native_actor_scheduler_arm_wake_io_owned(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket, int fd, uint32_t events,
        uint64_t delay_ns) {
    return arm_io_request(s, ticket, fd, events, 1, 1, delay_ns);
}

int ores_native_actor_scheduler_arm_wake_io_observe_timeout(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket, int fd, uint32_t events,
        uint64_t delay_ns) {
    return arm_io_request(s, ticket, fd, events, 1, 1, delay_ns);
}

int ores_native_actor_scheduler_cancel_wake_io(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!s) return 0;
    lock(s);
    WakeCredit* w = s->io_enabled ? matching_wake_locked(s, ticket) : NULL;
    int ok = w && w->state == WAKE_TRANSFERRED && w->io_watch;
    if (ok) {
        io_release_watch_locked(s, w->io_watch);
        w->io_watch = 0;
        w->io_revents = 0;
        ++s->io_cancelled;
        /* Exactly one terminal outcome: readiness lost the race. */
        (void)publish_wake_locked(s, w, ORES_NATIVE_WAKE_CANCELLED);
    }
    unlock(s);
    return ok;
}

OresNativeSuspensionReason ores_native_actor_scheduler_current_wake_reason(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!s || !ores_native_actor_scheduler_is_current_wake(s, ticket))
        return ORES_NATIVE_REASON_NONE;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    OresNativeSuspensionReason reason = w ? w->reason : ORES_NATIVE_REASON_NONE;
    unlock(s);
    return reason;
}

int ores_native_actor_scheduler_current_wake_timing(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket,
        OresNativeWakeTiming* out) {
    if (!s || !out || !ores_native_actor_scheduler_is_current_wake(s, ticket))
        return 0;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    int ok = w && w->state == WAKE_EXECUTING && w->published_clock_valid
        && w->claimed_clock_valid && w->claimed_ns >= w->published_ns;
    if (ok) *out = (OresNativeWakeTiming){w->published_ns, w->claimed_ns};
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_observe_turn_suspend(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!s || executing != s || executing_suspend_valid || !executing_context.id.execution) return 0;
    const OresNativeReleaseSource source = current_release_source();
    if (!source) return 0;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    const int ok = w && (w->state == WAKE_TRANSFERRED || w->state == WAKE_READY)
        && ticket.producer.scheduler_domain == executing_actor.scheduler_domain
        && ticket.producer.actor_slot == executing_actor.actor_slot
        && ticket.producer.generation == executing_actor.generation
        && w->originating_dispatch == executing_context.id.execution
        && w->release_source == source
        && (source != ORES_NATIVE_RELEASE_SOURCE_DATA
            || (executing_data_mail_sequence && w->originating_data_mail == executing_data_mail_sequence))
        && !s->retired && lane_accepts_work(&s->actors[ticket.producer.actor_slot])
        && ores_execution_owns_running(&s->actors[ticket.producer.actor_slot].authority, executing_claim);
    if (ok) {
        executing_suspend_ticket = ticket;
        executing_suspend_valid = 1;
    }
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_observe_data_suspend(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    return executing_kind == TURN_DATA && ores_native_actor_scheduler_observe_turn_suspend(s, ticket);
}

int ores_native_actor_scheduler_current_wake_turn_release(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket,
        OresNativeTurnReleaseObservation* out) {
    if (!s || !out || !ores_native_actor_scheduler_is_current_wake(s, ticket)) return 0;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    const int ok = w && w->state == WAKE_EXECUTING && w->data_release_valid
        && w->published_clock_valid && w->claimed_clock_valid
        && w->data_release.released_ns <= w->claimed_ns
        && ((w->data_release.kind == ORES_NATIVE_DATA_RELEASE_PENDING
                && w->data_release.released_ns <= w->published_ns)
            || (w->data_release.kind == ORES_NATIVE_DATA_RELEASE_ALREADY_PUBLISHED
                && w->published_ns <= w->data_release.released_ns));
    if (ok) *out = (OresNativeTurnReleaseObservation){w->data_release, w->originating_dispatch, w->release_source};
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_current_wake_data_release(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket,
        OresNativeDataReleaseObservation* out) {
    OresNativeTurnReleaseObservation observation;
    if (!out || !ores_native_actor_scheduler_current_wake_turn_release(s, ticket, &observation)
            || observation.source != ORES_NATIVE_RELEASE_SOURCE_DATA) return 0;
    *out = observation.timing;
    return 1;
}

uint32_t ores_native_actor_scheduler_current_wake_io_events(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!ores_native_actor_scheduler_is_current_wake(s, ticket)) return 0;
    lock(s);
    WakeCredit* w = matching_wake_locked(s, ticket);
    const uint32_t r = w ? w->io_revents : 0;
    unlock(s);
    return r;
}

size_t ores_native_actor_scheduler_pending_io_watches(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    size_t n = s->io_armed;
    unlock(s);
    return n;
}
int ores_native_actor_scheduler_is_current_wake(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!s || executing != s || !executing_wake_valid
            || !executing_claim.carrier
            || executing_wake.slot != ticket.slot
            || executing_wake.slot_generation != ticket.slot_generation
            || executing_wake.continuation_slot != ticket.continuation_slot
            || executing_wake.continuation_generation != ticket.continuation_generation
            || executing_wake.code_generation != ticket.code_generation
            || executing_wake.descriptor_generation != ticket.descriptor_generation
            || executing_wake.target.scheduler_domain != ticket.target.scheduler_domain
            || executing_wake.target.actor_slot != ticket.target.actor_slot
            || executing_wake.target.generation != ticket.target.generation)
        return 0;
    return ores_native_actor_scheduler_is_current_actor(s, ticket.producer);
}
/* Request-local SourceTask resume may access its original scope only on the
 * exact scheduler-issued continuation WAKE, with a successful READY outcome,
 * and only while its producer actor remains RUNNING on this physical carrier.
 * CANCELLED/FAILED, foreign callbacks and STOPPING cleanup fail closed. */
int ores_native_actor_scheduler_is_current_ready_wake(
        OresNativeActorScheduler* s, OresNativeWakeTicket ticket) {
    if (!ores_native_actor_scheduler_is_current_wake(s, ticket)
            || executing_wake_outcome != ORES_NATIVE_WAKE_READY)
        return 0;
    return ores_execution_owns_running(
        &s->actors[ticket.producer.actor_slot].authority, executing_claim);
}
size_t ores_native_actor_scheduler_outstanding_wake_loans(
        OresNativeActorScheduler* s, OresNativeActorRef producer) {
    if (!s) return 0;
    lock(s);
    size_t n = matching(s, producer) ? s->actors[producer.actor_slot].wake_live : 0;
    unlock(s);
    return n;
}
uint64_t ores_native_actor_scheduler_wakes_completed(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    uint64_t n = s->wakes_completed;
    unlock(s);
    return n;
}
int ores_native_actor_scheduler_publish_control(
    OresNativeActorScheduler* s, OresNativeActorRef parent, uint64_t payload) {
    if (!s) return 0;
    lock(s);
    int ok = !s->retired && s->control_callback && matching(s, parent)
        && !s->actors[parent.actor_slot].retired
        && !s->actors[parent.actor_slot].has_control
        && accepted_capacity_available(s)
        && execution_slot_available_locked(s);
    if (ok) {
        ActorLane* lane = &s->actors[parent.actor_slot];
        const int new_lane = !lane->active && !lane_has_work(lane);
        if (!ensure_workers_locked(s, s->runnable_lanes + (size_t)new_lane)) {
            if (s->rejected != UINT64_MAX) ++s->rejected;
            unlock(s);
            return 0;
        }
        if (new_lane) ++s->runnable_lanes;
        lane->control_payload = payload;
        lane->control_is_failure = 0;
        lane->has_control = 1;
        ++s->reserved_executions;
        ++s->accepted;
        ++s->outstanding;
        if (rq_sync_locked(s, (size_t)parent.actor_slot)) wake_one_locked(s);
        RQ_VALIDATE(s);
    } else if (s->rejected != UINT64_MAX) ++s->rejected;
    unlock(s);
    return ok;
}
/* Trusted host reservation before the child's first USER admission. */
int ores_native_actor_scheduler_bind_supervisor(
    OresNativeActorScheduler* s, OresNativeActorRef parent,
    OresNativeActorRef child) {
    if (!s) return 0;
    lock(s);
    int ok = !s->retired && s->panic_callback
        && matching(s, parent) && matching(s, child)
        && parent.actor_slot != child.actor_slot
        && !s->actors[parent.actor_slot].retired
        && !s->actors[child.actor_slot].retired
        && !s->actors[child.actor_slot].supervisor_bound
        && !s->actors[child.actor_slot].accepted_user_messages;
    if (ok) {
        OresNativeActorRef cursor = parent;
        for (size_t depth = 0; depth < s->actor_count; ++depth) {
            ActorLane* ancestor = &s->actors[cursor.actor_slot];
            if (!ancestor->supervisor_bound) break;
            cursor = ancestor->supervisor;
            if (!matching(s, cursor) || cursor.actor_slot == child.actor_slot) {
                ok = 0;
                break;
            }
            if (depth + 1 == s->actor_count) ok = 0;
        }
    }
    if (ok) {
        ActorLane* slot = &s->actors[child.actor_slot];
        slot->supervisor = parent;
        slot->supervisor_bound = 1;
    }
    unlock(s);
    return ok;
}
/* Called under the same lock as admission and dispatch. The active
 * turn has already left the ring and owns its own settlement. */
static void abandon_queued_data_locked(
        OresNativeActorScheduler* s, OresNativeActorRef actor) {
    ActorLane* lane = &s->actors[actor.actor_slot];
    if (lane->queued) {
        const size_t abandoned = lane->queued;
        if (s->reserved_executions < abandoned || s->outstanding < abandoned)
            abort();
        if (lane->abandoned_user_messages > UINT64_MAX - abandoned
                || s->abandoned_data > UINT64_MAX - abandoned)
            abort();

        /*
         * A lane remains counted as runnable while an active turn or CONTROL
         * envelope exists. Only an idle DATA-only lane disappears from the
         * runnable-lane set when its queued user mail is sealed away.
         */
        if (!lane->active && !lane->has_control && !lane->wake_ready
                && !lane->task_queued && !lane->cooperate_handle
                && !lane->cleanup_ready && lane->failure_head == RQ_NIL) {
            if (!s->runnable_lanes) abort();
            --s->runnable_lanes;
        }

        lane->head = lane->tail;
        lane->queued = 0;
        lane->abandoned_user_messages += (uint64_t)abandoned;
        s->abandoned_data += (uint64_t)abandoned;
        s->reserved_executions -= abandoned;
        s->outstanding -= abandoned;
        rq_sync_locked(s, (size_t)actor.actor_slot); /* leaves the DATA queue */
        RQ_VALIDATE(s);
    }
}

static void fence_panic_locked(OresNativeActorScheduler* s, OresNativeActorRef actor) {
    if (s->actors[actor.actor_slot].panic_fenced) return;
    s->actors[actor.actor_slot].panic_fenced = 1;
    s->actors[actor.actor_slot].data_health = ORES_NATIVE_HEALTH_UNHEALTHY;
    abandon_queued_data_locked(s, actor);
    const size_t i = (size_t)actor.actor_slot;
    drop_lane_waits_locked(s, i);
    activate_retained_cleanup_locked(s, i);
    /* An orphaned frame cannot be certified as unwound. Report
     * quarantine instead of blocking drain on a suppressed wake. */
    if (s->actors[i].retained_live && !s->cleanup_callback) {
        s->actors[i].cleanup_failed = 1;
        pthread_cond_broadcast(&s->drained);
    }
    if (!s->outstanding) pthread_cond_broadcast(&s->drained);
}

/* Only a physical source turn can close itself here. STOP may already
 * own retirement, but the active claim still pins this incarnation. */
int ores_native_actor_scheduler_fence_current_panic(
        OresNativeActorScheduler* s, OresNativeActorRef actor) {
    if ((executing_kind != TURN_DATA && executing_kind != TURN_WAKE && !executing_guest_task)
            || !ores_native_actor_scheduler_is_current_actor(s, actor)) return 0;
    lock(s);
    const int ok = matching(s, actor) && s->actors[actor.actor_slot].active;
    if (ok) fence_panic_locked(s, actor);
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_publish_failure(
    OresNativeActorScheduler* s, OresNativeActorRef parent,
    OresNativeActorTerminalFailure failure) {
    if (!s) return 0;
    lock(s);
    int ok = s->panic_callback && !s->retired
        && matching(s, parent) && matching(s, failure.child)
        && parent.actor_slot != failure.child.actor_slot
        && failure.kind >= ORES_NATIVE_CONTROL_PANIC
        && failure.kind <= ORES_NATIVE_CONTROL_STOPPED
        && s->actors[failure.child.actor_slot].supervisor_bound
        && s->actors[failure.child.actor_slot].supervisor.scheduler_domain == parent.scheduler_domain
        && s->actors[failure.child.actor_slot].supervisor.actor_slot == parent.actor_slot
        && s->actors[failure.child.actor_slot].supervisor.generation == parent.generation
        && s->actors[failure.child.actor_slot].failure_state == 0;
    /* An authenticated panic closes DATA before attempting CONTROL. A
     * retired supervisor or resource denial cannot reopen the child. */
    if (ok && failure.kind == ORES_NATIVE_CONTROL_PANIC) {
        fence_panic_locked(s, failure.child);
    }
    ok = ok && !s->actors[parent.actor_slot].retired
        && accepted_capacity_available(s)
        && execution_slot_available_locked(s);
    if (ok) {
        ActorLane* owner = &s->actors[parent.actor_slot];
        ActorLane* child = &s->actors[failure.child.actor_slot];
        const int new_lane = !owner->active && !lane_has_work(owner);
        if (!ensure_workers_locked(s, s->runnable_lanes + (size_t)new_lane)) {
            if (s->rejected != UINT64_MAX) ++s->rejected;
            unlock(s);
            return 0;
        }
        if (new_lane) ++s->runnable_lanes;
        child->failure = failure;
        child->failure_state = 1;
        child->failure_next = RQ_NIL;
        if (owner->failure_tail == RQ_NIL)
            owner->failure_head = (uint32_t)failure.child.actor_slot;
        else
            s->actors[owner->failure_tail].failure_next = (uint32_t)failure.child.actor_slot;
        owner->failure_tail = (uint32_t)failure.child.actor_slot;
        ++s->reserved_executions;
        ++s->accepted;
        ++s->outstanding;
        if (rq_sync_locked(s, (size_t)parent.actor_slot)) wake_one_locked(s);
        RQ_VALIDATE(s);
    } else if (s->rejected != UINT64_MAX) ++s->rejected;
    unlock(s);
    return ok;
}
uint64_t ores_native_actor_scheduler_control_completed(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    uint64_t n = s->control_completed;
    unlock(s);
    return n;
}
/* Activation cannot fail: a dedicated execution ID was already reserved by
 * the authenticated handler before it suspended. No new user DATA is
 * admitted or executed after STOP. */
static void activate_retained_cleanup_locked(
        OresNativeActorScheduler* s, size_t i) {
    ActorLane* lane=&s->actors[i];
    if (!s->cleanup_callback || !lane->retained_live
            || !lane->cleanup_reserved || lane->cleanup_ready
            || lane->cleanup_running || lane->cleanup_failed) return;
    size_t slot = 0;
    for (; slot < s->per_actor_capacity; ++slot) {
        RetainedDataCredit* credit = &lane->retained[slot];
        if (credit->state != RETAINED_EMPTY && credit->cleanup_reserved) {
            lane->cleanup_ticket = (OresNativeRetainedDataTicket){
                .actor = {s->domain, (uint64_t)i, lane->generation},
                .slot = (uint64_t)slot,
                .slot_generation = credit->generation,
                .execution_id = credit->execution_id
            };
            break;
        }
    }
    if (slot == s->per_actor_capacity || s->outstanding == SIZE_MAX) abort();
    if (!lane->active && !lane_has_work(lane)) ++s->runnable_lanes;
    lane->cleanup_ready=1;
    ++s->outstanding;
    rq_sync_locked(s, i);
    RQ_VALIDATE(s);
    wake_one_locked(s);
}
static int stop_locked(
        OresNativeActorScheduler* s,
        OresNativeActorRef actor,
        int abandon_queued_data) {
    if (!matching(s, actor) || s->actors[actor.actor_slot].retired)
        return 0;

    ActorLane* lane = &s->actors[actor.actor_slot];
    lane->requested_terminal_kind = ORES_NATIVE_TERMINATION_STOPPED;
    lane->retired = 1;

    if (abandon_queued_data) abandon_queued_data_locked(s, actor);

    if (!ores_execution_stop(&lane->authority, lane->generation)) abort();
    activate_retained_cleanup_locked(s, (size_t)actor.actor_slot);
    maybe_finish_stopped_locked(s, (size_t)actor.actor_slot);
    if (!s->outstanding) {
        /*
         * Defensive wake for accounting bugs: CONTROL/active/wake work should
         * keep outstanding nonzero once published. Reserved/transferred wake
         * loans are fenced separately by wake_live and settle terminal state
         * when released.
         */
        pthread_cond_broadcast(&s->drained);
    }
    return 1;
}

int ores_native_actor_scheduler_stop(OresNativeActorScheduler* s,
                                     OresNativeActorRef actor) {
    if (!s) return 0;
    lock(s);
    const int ok = stop_locked(s, actor, 0);
    unlock(s);
    return ok;
}

int ores_native_actor_scheduler_stop_sealed(OresNativeActorScheduler* s,
                                            OresNativeActorRef actor) {
    if (!s) return 0;
    lock(s);
    const int ok = stop_locked(s, actor, 1);
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_complete_scalar_child(OresNativeActorScheduler* s, int64_t value) {
    if (!ores_native_actor_scheduler_is_current_actor(s, executing_actor)) return 0;
    lock(s);
    SchedulerScalarJoin* join = &s->scalar_join;
    const int ok = !s->retired && !join->returned && matching(s, join->child)
        && join->child.actor_slot == executing_actor.actor_slot
        && lane_accepts_work(&s->actors[executing_actor.actor_slot]);
    if (ok) {
        join->returned = 1;
        join->value = value;
        /* The terminal path publishes once this turn and its loans retire. */
        if (!stop_locked(s, join->child, 1)) abort();
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_retain_resource(
        OresNativeActorScheduler* s, OresNativeActorRef actor) {
    if (!s) return 0;
    lock(s);
    int ok = matching(s, actor) && !s->retired
        && lane_accepts_work(&s->actors[actor.actor_slot])
        && s->actors[actor.actor_slot].resource_loans != UINT64_MAX
        && s->resource_loans != UINT64_MAX;
    if (ok) {
        ++s->actors[actor.actor_slot].resource_loans;
        ++s->resource_loans;
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_release_resource(
        OresNativeActorScheduler* s, OresNativeActorRef actor) {
    if (!s) return 0;
    lock(s);
    int ok = matching(s, actor)
        && s->actors[actor.actor_slot].resource_loans != 0
        && s->resource_loans != 0;
    if (ok) {
        --s->actors[actor.actor_slot].resource_loans;
        --s->resource_loans;
        maybe_finish_stopped_locked(s, (size_t)actor.actor_slot);
        pthread_cond_broadcast(&s->drained);
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_poll_ready(OresNativeActorScheduler* s,
                                           OresNativeActorRef actor) {
    if (!s) return 0;
    lock(s);
    int ready = matching(s, actor) && !s->retired && lane_accepts_work(&s->actors[actor.actor_slot]);
    unlock(s);
    return ready;
}
int ores_native_actor_scheduler_poll_done(OresNativeActorScheduler* s,
                                          OresNativeActorRef actor) {
    if (!s) return 0;
    lock(s);
    int done = matching(s, actor) && s->actors[actor.actor_slot].terminal_valid;
    unlock(s);
    return done;
}
int ores_native_actor_scheduler_terminal_state(
        OresNativeActorScheduler* s,
        OresNativeActorRef actor,
        OresNativeActorTerminalState* output) {
    if (!s || !output) return 0;
    lock(s);
    int available = matching(s, actor)
        && s->actors[actor.actor_slot].terminal_valid;
    if (available) *output = s->actors[actor.actor_slot].terminal;
    unlock(s);
    return available;
}
static int is_caller_driver_locked(const OresNativeActorScheduler* s) {
    return s->caller_state != CARRIER_THREADS && ores_native_caller_identity_matches(s->caller_identity);
}

int ores_native_actor_scheduler_wait_done(OresNativeActorScheduler* s,
                                          OresNativeActorRef actor) {
    if (!s || executing == s) return 0;
    lock(s);
    if (!matching(s, actor) || !s->actors[actor.actor_slot].retired) {
        unlock(s);
        return 0;
    }
    ActorLane* lane = &s->actors[actor.actor_slot];
    if (is_caller_driver_locked(s) && !lane->terminal_valid) {
        unlock(s);
        return 0;
    }
    if (lane->done_waiters == SIZE_MAX) { unlock(s); return 0; }
    ++lane->done_waiters;
    while (!lane->cleanup_failed && (lane_has_work(lane) || lane->active || lane->wake_live
        || lane->retained_live || lane->resource_loans
        || ores_execution_phase(&lane->authority) != ORES_EXEC_TERMINATED
        || !lane->terminal_valid)) {
        if (wait_drained_locked(s) != 0) abort();
    }
    const int success = !lane->cleanup_failed && lane->terminal_valid;
    --lane->done_waiters;
    unlock(s);
    return success;
}

static int reclaim_leaf_locked(OresNativeActorScheduler* s, ActorLane* a) {
    const uint64_t next = ores_execution_restart(&a->authority);
    if (next) {
        /* Preserve the authority mutex, monotonic turn sequence and fixed
         * ring allocations; scrub prior incarnation data and receipts. */
        memset(a->messages, 0, s->per_actor_capacity * sizeof(uint64_t));
        memset(a->mail_sequences, 0, s->per_actor_capacity * sizeof(uint64_t));
        a->head = a->tail = a->queued = 0;
        a->task_head = a->task_tail = a->task_queued = 0;
        a->wake_cursor = 0;
        a->has_control = a->control_is_failure = 0;
        a->control_payload = 0;
        a->supervisor = (OresNativeActorRef){0};
        a->supervisor_bound = a->failure_state = a->panic_fenced = 0;
        a->failure = (OresNativeActorTerminalFailure){0};
        a->accepted_user_messages = a->processed_user_messages = a->abandoned_user_messages = 0;
        a->requested_terminal_kind = 0;
        a->terminal_valid = 0;
#ifdef ORES_NATIVE_COVERAGE_LIFECYCLE_V1
        a->coverage_token = 0; /* old receipt remains in lifetime ledger */
#endif
        a->terminal = (OresNativeActorTerminalState){0};
        a->allocation_domain = (OresNativeAllocationDomainRef){0};
        a->last_carrier1 = 0; /* no prior-incarnation affinity hint */
        a->generation = next;
        a->spawned = a->retired = 0;
        a->data_health = ORES_NATIVE_HEALTH_UNKNOWN;
        RQ_VALIDATE(s);
    }
    return next != 0;
}

/* Opt-in trusted VM leaf reclamation. The caller separately confirms host
 * finalizers and owns VM registration. No TASK/WAKE profile is admitted
 * until its external continuation ownership can be proven. */
int ores_native_actor_scheduler_reclaim_supervised_leaf_v1(
        OresNativeActorScheduler* s, OresNativeActorRef actor) {
    if (!s || executing == s) return 0;
    lock(s);
    int ok = !s->retired && !s->wake_callback && !s->task_callback && !s->cleanup_callback
        && matching(s, actor);
    ActorLane* a = ok ? &s->actors[actor.actor_slot] : NULL;
    if (ok) ok = a->retired && a->terminal_valid && a->supervisor_bound
        && a->failure_state == 3 && a->failure_next == RQ_NIL
        && a->failure_tail == RQ_NIL && !a->active && !a->carrier_owner_valid
        && !lane_has_work(a) && !a->wake_live && !a->retained_live && !a->cleanup_failed && !a->resource_loans
        && !a->done_waiters;
    if (ok) {
        for (size_t i = 0; i < s->actor_count; ++i) {
            const ActorLane* child = &s->actors[i];
            if (child->spawned && child->supervisor_bound
                && child->supervisor.scheduler_domain == actor.scheduler_domain
                && child->supervisor.actor_slot == actor.actor_slot
                && child->supervisor.generation == actor.generation) { ok = 0; break; }
        }
        for (int k = 0; k < TURN_CLASSES; ++k)
            if (a->rq_in[k] || a->rq_next[k] != RQ_NIL || a->rq_prev[k] != RQ_NIL)
                ok = 0;
    }
    const int reclaimed = ok && reclaim_leaf_locked(s, a);
    unlock(s);
    return reclaimed;
}

/* Requires scheduler lock. Nothing of a normally stopped actor is left: no turn,
 * mail, task, wake, retained DATA, loan or waiter, and no child names it. */
static int stopped_leaf_locked(const OresNativeActorScheduler* s, const ActorLane* a,
                               OresNativeActorRef actor) {
    int ok = a->retired && a->terminal_valid
        && a->terminal.kind == ORES_NATIVE_TERMINATION_STOPPED && a->supervisor_bound
        && !a->failure_state && a->failure_next == RQ_NIL
        && a->failure_tail == RQ_NIL && !a->active && !a->carrier_owner_valid
        && !lane_has_work(a) && !a->wake_live && !a->wake_ready && !a->retained_live
        && !a->retained_in_callback && !a->cleanup_reserved && !a->cleanup_ready
        && !a->cleanup_running && !a->cleanup_failed && !a->resource_loans && !a->done_waiters
        && !a->critical_slot1 && !a->closing_channel1;
    if (ok) {
        for (size_t i = 0; i < s->actor_count; ++i) {
            const ActorLane* child = &s->actors[i];
            if (child->spawned && child->supervisor_bound
                    && child->supervisor.scheduler_domain == actor.scheduler_domain
                    && child->supervisor.actor_slot == actor.actor_slot
                    && child->supervisor.generation == actor.generation) { ok = 0; break; }
        }
        for (int k = 0; k < TURN_CLASSES; ++k)
            if (a->rq_in[k] || a->rq_next[k] != RQ_NIL || a->rq_prev[k] != RQ_NIL) ok = 0;
        for (size_t k = 0; k < s->wake_credits_per_actor; ++k) {
            const WakeCredit* w = &a->wakes[k];
            /* The first free credit is always taken, so none after one that
             * was never used was used either. Leave their pages untouched. */
            if (w->state == WAKE_EMPTY && !w->generation) break;
            if (w->state != WAKE_EMPTY || w->timer || w->io_watch || w->channel_queue ||
                    w->critical_slot1 || s->scalar_join.waiter == w) ok = 0;
        }
        for (size_t k = 0; k < s->per_actor_capacity; ++k)
            if (a->retained[k].state != RETAINED_EMPTY || a->retained[k].execution_id
                    || a->retained[k].cleanup_reserved) ok = 0;
    }
    return ok;
}

/* A bound supervisor can reclaim a normally stopped leaf on its own CONTROL
 * carrier after trusted external heap/frame finalization. WAKE and retained
 * DATA are supported only after all scheduler-owned escrow is empty. */
int ores_native_actor_scheduler_reclaim_stopped_leaf_v1(
        OresNativeActorScheduler* s, OresNativeActorRef supervisor, OresNativeActorRef actor) {
    if (!s || executing_kind != TURN_CONTROL ||
            !ores_native_actor_scheduler_is_current_actor(s, supervisor)) return 0;
    lock(s);
    int ok = !s->retired && s->wake_callback && s->cleanup_callback && !s->task_callback
        && matching(s, supervisor) && matching(s, actor)
        && supervisor.actor_slot != actor.actor_slot;
    ActorLane* a = ok ? &s->actors[actor.actor_slot] : NULL;
    if (ok) ok = a->supervisor.scheduler_domain == supervisor.scheduler_domain
        && a->supervisor.actor_slot == supervisor.actor_slot
        && a->supervisor.generation == supervisor.generation
        && stopped_leaf_locked(s, a, actor);
    const int reclaimed = ok && reclaim_leaf_locked(s, a);
    unlock(s);
    return reclaimed;
}

int ores_native_actor_scheduler_reclaim_ended_leaf_v1(
        OresNativeActorScheduler* s, OresNativeActorRef actor) {
    if (!s || ores_native_actor_scheduler_is_current_actor(s, actor)) return 0;
    lock(s);
    int result = 0;
    if (!s->retired && s->task_callback && matching(s, actor)) {
        ActorLane* a = &s->actors[actor.actor_slot];
        if (a->retired && a->active)
            result = -1;
        else if (!a->cooperate_handle && stopped_leaf_locked(s, a, actor))
            result = reclaim_leaf_locked(s, a);
    }
    unlock(s);
    return result;
}

#ifdef ORES_NATIVE_COVERAGE_LIFECYCLE_V1
int ores_native_actor_scheduler_coverage_configure_v1(
        OresNativeActorScheduler* s, size_t capacity,
        const uint8_t map[32], const uint8_t session[32]) {
    if (!s || executing || !capacity || capacity > ORES_NATIVE_SCHEDULER_MAX_ACTORS ||
            !map || !session) return 0;
    lock(s);
    int ok = 0;
    if (!s->retired && !s->coverage_ever_spawned && !s->coverage.entries &&
            !s->started_workers && capacity <= SIZE_MAX / sizeof(OresCoverageEntryV1)) {
        OresCoverageEntryV1* entries = calloc(capacity, sizeof(*entries));
        if (entries) {
            ok = ores_coverage_init_v1(&s->coverage, entries, capacity, s->domain, map, session);
            if (!ok) free(entries);
        }
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_coverage_freeze_v1(OresNativeActorScheduler* s) {
    if (!s || executing) return 0;
    lock(s);
    int ok = s->coverage.entries != NULL;
    if (ok) s->coverage.frozen = 1;
    unlock(s);
    return ok;
}
OresCoverageLifecycleStatusV1 ores_native_actor_scheduler_coverage_snapshot_v1(
        OresNativeActorScheduler* s, OresCoverageLifecycleReportV1* out) {
    if (!s || executing) return ORES_COVERAGE_PENDING_V1;
    lock(s);
    OresCoverageLifecycleStatusV1 status = ores_coverage_snapshot_v1(&s->coverage, out);
    unlock(s);
    return status;
}
OresCoverageLifecycleStatusV1 ores_native_actor_scheduler_coverage_publish_v1(
        OresNativeActorScheduler* s, OresCoverageLifecycleReportV1* out) {
    if (!s || executing) return ORES_COVERAGE_PENDING_V1;
    lock(s);
    OresCoverageLifecycleStatusV1 status = ores_coverage_publish_v1(&s->coverage, out);
    unlock(s);
    return status;
}
#endif
void ores_native_actor_scheduler_retire(OresNativeActorScheduler* s) {
    if (!s) abort();
    lock(s);
    s->retired = 1;
#ifdef ORES_NATIVE_COVERAGE_LIFECYCLE_V1
    if (s->coverage.entries) s->coverage.frozen = 1;
#endif
    for (size_t i = 0; i < s->actor_count; ++i) {
        ActorLane* lane = &s->actors[i];
        if (lane->spawned && !lane->retired)
            lane->requested_terminal_kind = ORES_NATIVE_TERMINATION_RUNTIME_RETIRED;
        lane->retired = 1;
        if (lane->spawned) {
            if (ores_execution_phase(&lane->authority) != ORES_EXEC_STOPPING
                && ores_execution_phase(&lane->authority) != ORES_EXEC_TERMINATED)
                if (!ores_execution_stop(&lane->authority, lane->generation)) abort();
            activate_retained_cleanup_locked(s, i);
            maybe_finish_stopped_locked(s, i);
        }
    }
    wake_all_locked(s);
    unlock(s);
}
int ores_native_actor_scheduler_is_any_current_carrier(void) {
    return executing != NULL;
}
int ores_native_actor_scheduler_is_current_carrier(OresNativeActorScheduler* s) {
    return s && executing == s;
}
/* A pair of native actor generations must remain live across the entire
 * bounded host commit. Ordinary STOP, sealed STOP and global retirement
 * all arbitrate using this same lifecycle lock. The callback is restricted
 * to allocation-free bookkeeping and must never reenter scheduler APIs. */
int ores_native_actor_scheduler_commit_if_both_live_v1(
        OresNativeActorScheduler* s, OresNativeActorRef sender,
        OresNativeActorRef recipient, OresNativeActorBoundedCommitV1 commit,
        void* opaque) {
    if (!s || !commit) return 0;
    lock(s);
    int live = !s->retired && matching(s, sender) && matching(s, recipient);
    if (live) {
        ActorLane* from = &s->actors[sender.actor_slot];
        ActorLane* to = &s->actors[recipient.actor_slot];
        live = !from->retired && !to->retired && !from->panic_fenced && !to->panic_fenced;
        if (live) {
            const OresExecutionPhase from_phase =
                ores_execution_phase(&from->authority);
            const OresExecutionPhase to_phase =
                ores_execution_phase(&to->authority);
            live = (from_phase == ORES_EXEC_READY ||
                    from_phase == ORES_EXEC_RUNNING ||
                    from_phase == ORES_EXEC_SUSPENDED)
                && (to_phase == ORES_EXEC_READY ||
                    to_phase == ORES_EXEC_RUNNING ||
                    to_phase == ORES_EXEC_SUSPENDED);
        }
    }
    const int accepted = live ? (commit(opaque) != 0) : 0;
    unlock(s);
    return accepted;
}
int ores_native_actor_scheduler_in_any_actor_turn(void) {
    /* executing is installed only during a scheduler-owned callback and
     * cleared before leaving it, including CONTROL and WAKE callbacks.
     * A synthetic SourceTask worker is not exempt from this fence. */
    return executing != NULL
        && executing_actor.scheduler_domain != 0
        && executing_claim.carrier != 0;
}
/* Actor-specific authority, not merely membership in the same worker pool. */
int ores_native_actor_scheduler_is_current_actor(
        OresNativeActorScheduler* s, OresNativeActorRef actor) {
    if (!s || executing != s
            || !actor.scheduler_domain
            || actor.scheduler_domain != executing_actor.scheduler_domain
            || actor.actor_slot != executing_actor.actor_slot
            || actor.generation != executing_actor.generation
            || !executing_claim.carrier)
        return 0;
    // An active callback pins its scheduler/lane; only the authority mutex
    // is acquired here, never while an actor callback itself is invoked.
    return ores_execution_owns(&s->actors[actor.actor_slot].authority, executing_claim);
}
/* Retained DATA receipts are actor-generation-fenced and have a separate
 * preallocated slot incarnation. Caller-supplied tickets are never trusted. */
/* Requires the scheduler lock, or the ticket actor's live execution claim. */
static RetainedDataCredit* matching_retained_locked(
        OresNativeActorScheduler* s, OresNativeRetainedDataTicket ticket) {
    if (!matching(s, ticket.actor) || ticket.slot >= s->per_actor_capacity
            || !ticket.slot_generation || !ticket.execution_id)
        return NULL;
    RetainedDataCredit* credit =
        &s->actors[ticket.actor.actor_slot].retained[ticket.slot];
    return credit->state != RETAINED_EMPTY
        && credit->generation == ticket.slot_generation
        && credit->execution_id == ticket.execution_id ? credit : NULL;
}
int ores_native_actor_scheduler_configure_retained_cleanup(
        OresNativeActorScheduler* s, OresNativeActorRetainedCleanupFn callback) {
    if (!s || !callback || executing == s) return 0;
    lock(s);
    const int ok = !s->retired && !s->cleanup_callback
        && !s->started_workers && !s->accepted && !s->outstanding
        && !s->reserved_executions && !s->reserved_wakes;
    if (ok) s->cleanup_callback=callback;
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_retained_cleanup_failed(
        OresNativeActorScheduler* s, OresNativeActorRef actor) {
    if (!s) return 0;
    lock(s);
    const int failed=matching(s, actor)
        && s->actors[actor.actor_slot].cleanup_failed;
    unlock(s);
    return failed;
}
int ores_native_actor_scheduler_retain_current_data(
        OresNativeActorScheduler* s, OresNativeRetainedDataTicket* out) {
    if (out) *out = (OresNativeRetainedDataTicket){0};
    if (!s || !out || executing != s || executing_kind != TURN_DATA
            || executing_retained_valid || !executing_context.id.execution
            || !ores_native_actor_scheduler_is_current_actor(s, executing_actor))
        return 0;
    const OresNativeActorRef actor = executing_actor;
    const uint64_t execution_id = executing_context.id.execution;
    lock(s);
    ActorLane* lane = &s->actors[actor.actor_slot];
    int ok = lane->active && lane->carrier_owner_valid
        && pthread_equal(lane->carrier_owner, pthread_self())
        && matching(s, actor) && !s->retired && !lane->retired && !lane->panic_fenced
        && lane->retained_live < lane->receive_limit
        && (!s->cleanup_callback
            || (execution_slot_available_locked(s)
                && accepted_capacity_available(s)));
    size_t slot = 0;
    if (ok) {
        for (; slot < s->per_actor_capacity; ++slot)
            if (lane->retained[slot].state == RETAINED_EMPTY
                    && lane->retained[slot].generation != UINT64_MAX)
                break;
        ok = slot < s->per_actor_capacity;
    }
    if (ok) {
        RetainedDataCredit* credit=&lane->retained[slot];
        ++credit->generation;
        credit->execution_id=execution_id;
        credit->state=RETAINED_IN_CALLBACK;
        ++lane->retained_live;
        lane->retained_in_callback=1;
        *out=(OresNativeRetainedDataTicket){
            .actor=actor, .slot=(uint64_t)slot,
            .slot_generation=credit->generation, .execution_id=execution_id
        };
        if (s->cleanup_callback) {
            /* Reserve CPU turn ID BEFORE suspension. No extra outstanding
             * callback is counted unless STOP actually activates cleanup. */
            ++s->reserved_executions;
            ++s->reserved_cleanup_acceptances;
            credit->cleanup_reserved=1;
            ++lane->cleanup_reserved;
        }
        executing_retained_ticket=*out;
        executing_retained_valid=1;
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_is_current_retained_data(
        OresNativeActorScheduler* s, OresNativeRetainedDataTicket ticket) {
    if (!s || (executing_kind != TURN_TASK && executing_kind != TURN_COOPERATE
            && executing_kind != TURN_WAKE && executing_kind != TURN_CLEANUP)
            || !ores_native_actor_scheduler_is_current_actor(s, ticket.actor)) return 0;
    /* No scheduler lock: the physical execution claim checked above means this
     * thread is the actor's running carrier. Every write to a retained credit,
     * and every lane generation change, is made either by that carrier or while
     * the lane is inactive. The dequeue that activated this turn took the
     * scheduler lock, so earlier writes happen before these reads. */
    const RetainedDataCredit* credit = matching_retained_locked(s, ticket);
    return credit && credit->state == RETAINED_PENDING;
}

static int settle_retained_data(
        OresNativeActorScheduler* s, OresNativeRetainedDataTicket ticket,
        int abandoned) {
    /* A timer producer never owns the actor heap: even after STOP, only a
     * currently authenticated actor turn may acknowledge physical cleanup. */
    if (!s || !ores_native_actor_scheduler_is_current_actor(s, ticket.actor))
        return 0;
    lock(s);
    RetainedDataCredit* credit=matching_retained_locked(s, ticket);
    int ok = credit && credit->state == RETAINED_PENDING
        && !s->actors[ticket.actor.actor_slot].cleanup_failed;
    if (ok) {
        ActorLane* lane=&s->actors[ticket.actor.actor_slot];
        if (!lane->active || !lane->carrier_owner_valid
                || !pthread_equal(lane->carrier_owner, pthread_self())
                || !lane->retained_live || !s->outstanding)
            abort();
        if ((!abandoned && (lane->processed_user_messages == UINT64_MAX
                        || s->completed == UINT64_MAX))
                || (abandoned && lane->abandoned_user_messages == UINT64_MAX))
            abort();
        if (credit->cleanup_reserved) {
            if (!lane->cleanup_reserved || !s->reserved_executions
                    || !s->reserved_cleanup_acceptances) abort();
            --s->reserved_executions;
            --s->reserved_cleanup_acceptances;
            --lane->cleanup_reserved;
            credit->cleanup_reserved=0;
            if (lane->cleanup_ready
                    && lane->cleanup_ticket.slot == ticket.slot
                    && lane->cleanup_ticket.slot_generation == ticket.slot_generation
                    && lane->cleanup_ticket.execution_id == ticket.execution_id) {
                if (!s->outstanding) abort();
                lane->cleanup_ready=0;
                lane->cleanup_ticket=(OresNativeRetainedDataTicket){0};
                --s->outstanding;
            }
        }
        --lane->retained_live;
        --s->outstanding;
        if (abandoned) {
            if (s->abandoned_data == UINT64_MAX) abort();
            ++lane->abandoned_user_messages;
            ++s->abandoned_data;
        }
        else {
            ++lane->processed_user_messages;
            ++s->completed;
        }
        credit->state=RETAINED_EMPTY;
        credit->execution_id=0;
        if (lane->retired || lane->panic_fenced)
            activate_retained_cleanup_locked(s, (size_t)ticket.actor.actor_slot);
        maybe_finish_stopped_locked(s, (size_t)ticket.actor.actor_slot);
        if (!s->outstanding) {
            pthread_cond_broadcast(&s->drained);
            if (s->retired) pthread_cond_broadcast(&s->ready);
        }
    }
    unlock(s);
    return ok;
}
int ores_native_actor_scheduler_complete_retained_data(
        OresNativeActorScheduler* s, OresNativeRetainedDataTicket ticket) {
    return settle_retained_data(s, ticket, 0);
}
int ores_native_actor_scheduler_abandon_retained_data(
        OresNativeActorScheduler* s, OresNativeRetainedDataTicket ticket) {
    return settle_retained_data(s, ticket, 1);
}
size_t ores_native_actor_scheduler_retained_data_count(
        OresNativeActorScheduler* s, OresNativeActorRef actor) {
    if (!s) return 0;
    lock(s);
    size_t count = matching(s, actor) ? s->actors[actor.actor_slot].retained_live : 0;
    unlock(s);
    return count;
}
size_t ores_native_actor_scheduler_data_load(
        OresNativeActorScheduler* s, OresNativeActorRef actor) {
    if (!s) return 0;
    lock(s);
    size_t count = matching(s, actor) ? actor_data_occupancy(&s->actors[actor.actor_slot]) : 0;
    unlock(s);
    return count;
}
int ores_native_actor_scheduler_drain_receives(
        OresNativeActorScheduler* s, int drain) {
    if (!s || !ores_native_actor_scheduler_is_current_actor(s, executing_actor)) return 0;
    const OresNativeActorRef actor = executing_actor;
    lock(s);
    const int ok = matching(s, actor) && s->actors[actor.actor_slot].active;
    /* The lane is active, so its readiness is derived again when it ends. */
    if (ok) s->actors[actor.actor_slot].drain_receives = drain != 0;
    unlock(s);
    return ok;
}
/* Original user DATA-mail sequence is available only while the authenticated
 * actor callback is RUNNING on this scheduler's physical carrier. It is not
 * available to CONTROL, WAKE, detached Tasks or external Future producers.
 * The sequence was minted at mailbox admission, not recovered from payload. */
int ores_native_actor_scheduler_current_data_mail_sequence(
        OresNativeActorScheduler* s, OresNativeActorRef actor,
        uint64_t* out_sequence) {
    if (!s || !out_sequence || executing != s
            || !executing_data_mail_sequence || !actor.scheduler_domain
            || actor.scheduler_domain != executing_actor.scheduler_domain
            || actor.actor_slot != executing_actor.actor_slot
            || actor.generation != executing_actor.generation
            || !executing_claim.carrier)
        return 0;
    if (!ores_execution_owns_running(
            &s->actors[actor.actor_slot].authority, executing_claim))
        return 0;
    *out_sequence = executing_data_mail_sequence;
    return 1;
}

int ores_native_actor_scheduler_current_execution_context(
        OresNativeActorScheduler* s, OresNativeExecutionContext* out) {
    if (!s || !out || executing != s || !executing_context.id.runtime_domain
            || !executing_context.id.execution)
        return 0;
    if (!ores_native_actor_scheduler_is_current_actor(s, executing_actor))
        return 0;
    *out = executing_context;
    return 1;
}
int ores_native_actor_scheduler_signal_control(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    int ok = !s->retired;
    if (ok) wake_all_locked(s);
    unlock(s);
    return ok;
}
static int any_cleanup_failed_locked(OresNativeActorScheduler* s) {
    for (size_t i = 0; i < s->actor_count; ++i)
        if (s->actors[i].cleanup_failed) return 1;
    return 0;
}
int ores_native_actor_scheduler_drain(OresNativeActorScheduler* s) {
    if (!s || executing == s) return 0;
    lock(s);
    while ((s->outstanding || s->resource_loans) && !is_caller_driver_locked(s)
            && !any_cleanup_failed_locked(s))
        if (wait_drained_locked(s) != 0) abort();
    const int success = !s->outstanding && !s->resource_loans && !any_cleanup_failed_locked(s);
    unlock(s);
    return success;
}
int ores_native_actor_scheduler_try_destroy(OresNativeActorScheduler* s) {
    if (!s || executing == s) return 0;
    lock(s);
    int ready = s->caller_state != CARRIER_CALLER_RUNNING
        && s->retired && !s->outstanding && !s->reserved_wakes
        && !s->reserved_cleanup_acceptances && !s->reserved_executions && !s->resource_loans;
    if (ready) {
        for (size_t i = 0; i < s->actor_count; ++i) {
            ActorLane* lane = &s->actors[i];
            if (lane->spawned
                && (ores_execution_phase(&lane->authority) != ORES_EXEC_TERMINATED
                    || !lane->terminal_valid)) {
                ready = 0;
                break;
            }
        }
    }
    if (ready) wake_all_locked(s);
    unlock(s);
    if (!ready) return 0;
    /* Caller must externally fence producers; no concurrent API calls now. */
    for (size_t i = 0; i < s->started_workers; ++i)
        if (pthread_join(s->threads[i], NULL) != 0) abort();
    if (pthread_cond_destroy(&s->drained) != 0
        || pthread_cond_destroy(&s->ready) != 0
        || pthread_mutex_destroy(&s->lock) != 0) abort();
    if (s->timer_wheel) {
        if (pthread_cond_destroy(&s->timer_cv) != 0) abort();
        ores_timer_wheel_destroy(s->timer_wheel);
        if (s->timer_wheel_owned) free(s->timer_wheel);
    }
    if (s->io_enabled) {
        close(s->io_poll_fd);
        if (s->io_wake_fd >= 0) close(s->io_wake_fd);
        free(s->io_next); free(s->io_fd); free(s->io_watched); free(s->io_generation);
        free(s->io_events); free(s->io_owner_slot); free(s->io_owner_credit);
    }
    free(s->channel_storage);
    free(s->channels);
    free(s->critical);
    for (size_t i = 0; i < s->actor_count; ++i)
        if (!ores_execution_destroy(&s->actors[i].authority)) abort();
    free(s->carrier_slots);
    free(s->threads);
    free(s->slots);
    free(s->sequence_slots);
    free(s->task_slots);
    free(s->wake_slots);
    free(s->retained_slots);
    free(s->actors);
#ifdef ORES_NATIVE_COVERAGE_LIFECYCLE_V1
    free(s->coverage.entries);
#endif
    free(s);
    return 1;
}
static uint64_t counter(OresNativeActorScheduler* s, int which) {
    if (!s) abort();
    lock(s);
    uint64_t n = which == 0 ? s->accepted : which == 1 ? s->rejected : s->completed;
    unlock(s);
    return n;
}
size_t ores_native_actor_scheduler_started_carriers(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    size_t count = s->started_workers;
    unlock(s);
    return count;
}
int ores_native_actor_scheduler_enable_carrier_observation(OresNativeActorScheduler* s) {
    if (!s || executing == s) return 0;
    lock(s);
    const int pristine = s->caller_state == CARRIER_THREADS && !s->retired
        && !s->started_workers && !s->accepted && !s->outstanding;
    if (pristine) s->observe_carriers = 1;
    unlock(s);
    return pristine;
}
int ores_native_actor_scheduler_observe_carriers(OresNativeActorScheduler* s,
        OresNativeCarrierObservation* observations, size_t count, size_t* peak_running) {
    if (!s || !observations || !peak_running) return 0;
    lock(s);
    const int ok = s->observe_carriers && count == s->started_workers
        && s->carriers_checked_in == s->started_workers;
    if (ok) {
        *peak_running = s->observed_peak_running;
        for (size_t i = 0; i < count; ++i) observations[i] = s->carrier_slots[i].observation;
    }
    unlock(s);
    return ok;
}
uint64_t ores_native_actor_scheduler_accepted(OresNativeActorScheduler* s) {
    return counter(s, 0);
}
uint64_t ores_native_actor_scheduler_rejected(OresNativeActorScheduler* s) {
    return counter(s, 1);
}
uint64_t ores_native_actor_scheduler_completed(OresNativeActorScheduler* s) {
    return counter(s, 2);
}
uint64_t ores_native_actor_scheduler_abandoned_data(OresNativeActorScheduler* s) {
    if (!s) abort();
    lock(s);
    const uint64_t n = s->abandoned_data;
    unlock(s);
    return n;
}

int ores_native_actor_scheduler_set_affinity_window(
        OresNativeActorScheduler* s, uint32_t window) {
    if (!s || window > AFFINITY_WINDOW_MAX) return 0;
    lock(s);
    s->affinity_window = window;
    for (int k = 0; k < TURN_CLASSES; ++k) s->head_skips[k] = 0;
    unlock(s);
    return 1;
}

uint64_t ores_native_actor_scheduler_affine_picks(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    const uint64_t picks = s->affine_picks;
    unlock(s);
    return picks;
}

/* Observability only: a carrier switch does not transfer execution authority.
 * Both counters are read under the scheduler lock and saturate on overflow. */
uint64_t ores_native_actor_scheduler_carrier_migrations(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    const uint64_t count = s->carrier_migrations;
    unlock(s);
    return count;
}
uint64_t ores_native_actor_scheduler_continuation_migrations(OresNativeActorScheduler* s) {
    if (!s) return 0;
    lock(s);
    const uint64_t count = s->continuation_migrations;
    unlock(s);
    return count;
}
