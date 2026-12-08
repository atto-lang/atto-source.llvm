#include "oreslang/runtime/SourceActorBootstrap.h"
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include "oreslang/runtime/SourceActorScalarVM.h"
#include "oreslang/runtime/SourceActorSettlementV1.h"
#include "oreslang/runtime/NativeOresVM.h"
#include "oreslang/runtime/NativeAwaitTraceBridge.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SOURCE_ACTOR_MAGIC UINT64_C(0x4f52455353504157)
#define SOURCE_GROUP_SLOTS 64u
#define SOURCE_GROUP_ROOT_SLOT (SOURCE_GROUP_SLOTS - 1u)
#define SOURCE_GROUP_CARRIERS 4u
#define SOURCE_GROUP_MAILBOX 128u
#define SOURCE_TRACE_EXECUTIONS 128u
#define SOURCE_TRACE_CONTINUATIONS 128u
#define SOURCE_ACTOR_FRAME_WORDS ORES_SCALAR_ARENA_WORDS
#define SOURCE_SCALAR_FRAME_BASE ORES_SCALAR_DIRECT_SLOTS
#define SOURCE_SCALAR_FRAME_WORDS ORES_SCALAR_FRAME_WORDS
#define SOURCE_SCALAR_FRAME_MAGIC UINT64_C(0x4154544f46524d33)
#define SOURCE_SCALAR_TAG_I64 UINT64_C(1)
#define SOURCE_SCALAR_TAG_BOOL UINT64_C(2)
#define SOURCE_SCALAR_MAX_FUEL UINT64_C(2000000)
#define SOURCE_SCALAR_CHECK_INTERVAL UINT64_C(256)

/* Machine/layout invariants are compile-time, not runtime guesses. The
 * shared first 32 words belong solely to the M2 scalar handler places.
 * A typed VM frame cannot overlap them or spill outside the actor's heap. */
_Static_assert(sizeof(OresActorScalarInstruction) == 16,
    "LLVM/native scalar instruction ABI must be two i64 words");
_Static_assert(offsetof(OresActorScalarProgram, function_entries)
        == 3 * sizeof(uint64_t),
    "LLVM/native scalar program ABI metadata layout mismatch");
_Static_assert(SOURCE_SCALAR_FRAME_BASE
        + ORES_SCALAR_MAX_FRAMES * SOURCE_SCALAR_FRAME_WORDS
        <= SOURCE_ACTOR_FRAME_WORDS,
    "bounded scalar frames exceed source actor incarnation quota");
_Static_assert(1u + 16u + 8u + 1u <= SOURCE_SCALAR_FRAME_BASE,
    "M2 scalar argument, cached fields and temporary local slots overlap VM frames");
#define SOURCE_ROOT_CONTROL_SUSPEND UINT64_C(1)
#define SOURCE_ROOT_CONTROL_RESUME UINT64_C(2)
#define SOURCE_ROOT_CONTROL_DONE_SUSPEND UINT64_C(3)
#define SOURCE_ROOT_CONTROL_DONE_RESUME UINT64_C(4)
/* Current source actor bootstrap supports a single immutable code image. */
#define SOURCE_ACTOR_BOOTSTRAP_CODE_GENERATION UINT64_C(1)

typedef struct {
    OresLogicalFrameV1 frame;
    OresLogicalFrameObligationV1 continuation_pin;
    OresNativeWakeTicket wake;
    OresNativeWakeTicket timer;
    OresNativeRetainedDataTicket data;
    size_t next_step;
} SourceActorAwait;

typedef struct {
    uint64_t magic;
    uint64_t id;
    OresActorI64Heap* heap;
    OresNativeActorLogicalFramesV1* logical_frames;
    atomic_int logical_frame_failed;
    uint64_t* frame_words; /* actor-incarnation-owned, not carrier-stack memory */
    atomic_int frame_active; /* admits at most one source callback */
    atomic_int frame_vm_error; /* sticky, per-actor fail-stop reason */
    atomic_int frame_vm_active; /* forbids nested VM frame overwrite */
    atomic_uint_fast64_t frame_vm_checkpoints;
    atomic_uint_fast64_t frame_vm_peak_frames;
    atomic_uint_fast64_t frame_vm_steps;
    atomic_uint_fast64_t frame_vm_tail_calls;
    atomic_uint_fast64_t frame_vm_non_tail_calls;
    uint64_t frame_domain;
    uint64_t frame_epoch;
    uint64_t frame_slot_calls;
    uint64_t frame_high_water;
    OresNativeActorRef ref;
    OresSourceActorInit constructor;
    OresSourceActorMessage on_message;
    OresSourceActorTaskBody task_body;
    OresSourceActorTaskResume task_resume;
    const OresSourceActorTaskStep* task_steps;
    size_t task_step_count;
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    atomic_uint_fast64_t test_timer_arms;
#endif
    /* Accessed only under this actor's authenticated physical lease. */
    SourceActorAwait awaiting;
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
    OresNativeVM* vm;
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
    .startup_changed = PTHREAD_COND_INITIALIZER
};
/* Protected by group.mutex. Never wraps or resets across VM group reopen. */
static uint64_t next_actor_id = UINT64_C(4100);
static _Thread_local OresNativeExecutionHandle current_source_execution;

/* Defined below; the test hooks in the next block call them first. C99 and
 * later reject implicit declarations (an error in clang 16+). */
static void ensure(int condition);
static void group_lock(void);
static void group_unlock(void);

/* Legacy scalar interpreter storage is physical callback scratch only.
 * Retained Task frames remain exclusively owned by logical_frames. */
static _Thread_local SourceActor* current_source_frame_actor;
static _Thread_local int source_scalar_receiver;
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
static atomic_int test_hold_scalar_checkpoint;
static atomic_int test_scalar_checkpoint_entered;
static atomic_int test_inject_nested_scalar_vm;
void oreslang_source_actor_test_reenter_scalar_vm_once(void) {
    atomic_store_explicit(&test_inject_nested_scalar_vm, 1,
        memory_order_release);
}
void oreslang_source_actor_test_hold_scalar_checkpoint(int hold) {
    if (hold)
        atomic_store_explicit(&test_scalar_checkpoint_entered, 0,
            memory_order_release);
    atomic_store_explicit(&test_hold_scalar_checkpoint, hold != 0,
        memory_order_release);
}
int oreslang_source_actor_test_scalar_checkpoint_entered(void) {
    return atomic_load_explicit(&test_scalar_checkpoint_entered,
        memory_order_acquire);
}
uint64_t oreslang_source_actor_test_scalar_checkpoint_count(void* raw) {
    SourceActor* actor = (SourceActor*)raw;
    if (!actor || actor->magic != SOURCE_ACTOR_MAGIC)
        return UINT64_MAX;
    return atomic_load_explicit(&actor->frame_vm_checkpoints,
        memory_order_acquire);
}
uint64_t oreslang_source_actor_test_scalar_dispatched_steps(void* raw) {
    SourceActor* actor = (SourceActor*)raw;
    if (!actor || actor->magic != SOURCE_ACTOR_MAGIC)
        return UINT64_MAX;
    return atomic_load_explicit(&actor->frame_vm_steps,
        memory_order_acquire);
}
#endif

/*
 * The C ABI for compiler-owned scalar actor frame places. The native heap
 * grants the physical actor turn; this per-incarnation byte store owns its
 * separate logical scalar slots. It is intentionally not an OS stack or an
 * arbitrary pointer-escape boundary: only closed scalar compiler lowering
 * may obtain a slot pointer while the originating actor turn is live.
 */
static void source_frame_enter(SourceActor* actor, OresActorTurn turn, int receiver) {
    ensure(actor && actor->magic == SOURCE_ACTOR_MAGIC
        && actor->frame_words != NULL && turn.domain && turn.epoch
        && current_source_frame_actor == NULL);
    int expected = 0;
    ensure(atomic_compare_exchange_strong_explicit(
        &actor->frame_active, &expected, 1,
        memory_order_acq_rel, memory_order_acquire));
    actor->frame_domain = turn.domain;
    actor->frame_epoch = turn.epoch;
    current_source_frame_actor = actor;
    source_scalar_receiver = receiver;
}

int oreslang_source_actor_frame_i64_slot_checked(
        uint64_t domain, uint64_t epoch, uint64_t index, int64_t** out) {
    if (!out) return 0;
    *out = NULL;
    SourceActor* actor = current_source_frame_actor;
    if (!actor || actor->magic != SOURCE_ACTOR_MAGIC
        || !actor->frame_words || !domain || !epoch
        || actor->frame_domain != domain || actor->frame_epoch != epoch
        || !ores_scalar_direct_slot_valid(index)
        || atomic_load_explicit(&actor->frame_active, memory_order_acquire) != 1)
        return 0;
    if (actor->frame_slot_calls == UINT64_MAX)
        return 0; /* terminal accounting overflow, no silent wrap */
    ++actor->frame_slot_calls;
    if (actor->frame_high_water < index + 1)
        actor->frame_high_water = index + 1;
    *out = (int64_t*)(actor->frame_words + index);
    return 1;
}

int64_t* oreslang_source_actor_frame_i64_slot(
        uint64_t domain, uint64_t epoch, uint64_t index) {
    int64_t* result = NULL;
    ensure(oreslang_source_actor_frame_i64_slot_checked(
        domain, epoch, index, &result));
    return result;
}

static void source_frame_leave(SourceActor* actor, OresActorTurn turn) {
    ensure(actor && current_source_frame_actor == actor
        && actor->frame_domain == turn.domain
        && actor->frame_epoch == turn.epoch
        && atomic_load_explicit(&actor->frame_active, memory_order_acquire) == 1);
    ensure(atomic_load_explicit(&actor->frame_vm_active, memory_order_acquire) == 0);
    /* No compiler-generated pointer into this storage may survive the turn.
     * Use volatile stores to prevent the terminal wipe being optimized away. */
    volatile uint64_t* bytes = (volatile uint64_t*)actor->frame_words;
    for (size_t i = 0; i < SOURCE_ACTOR_FRAME_WORDS; ++i)
        bytes[i] = 0;
    actor->frame_domain = 0;
    actor->frame_epoch = 0;
    source_scalar_receiver = 0;
    current_source_frame_actor = NULL;
    atomic_store_explicit(&actor->frame_active, 0, memory_order_release);
}


/*
 * M3 source-compiled unary scalar frame machine. All frame state lives in
 * actor->frame_words, 64 bounded frames x 48 words, not a C recursive call
 * chain. Every frame contains typed PC, function, parameter, locals, operand
 * slots and an actor-generation/turn lease. Metadata/code are readonly
 * compiler-owned program constants. A malformed program fails closed before
 * executing an instruction; dynamically malformed frames also fail closed.
 */
static uint64_t scalar_bits(int64_t value) {
    uint64_t raw;
    memcpy(&raw, &value, sizeof(raw));
    return raw;
}
static int64_t scalar_signed(uint64_t bits) {
    int64_t value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}
static uint64_t* scalar_frame(SourceActor* actor, size_t depth) {
    return actor->frame_words + SOURCE_SCALAR_FRAME_BASE
        + depth * SOURCE_SCALAR_FRAME_WORDS;
}
static void scalar_clear_frame(SourceActor* actor, size_t depth) {
    volatile uint64_t* words = (volatile uint64_t*)scalar_frame(actor, depth);
    for (size_t i = 0; i < SOURCE_SCALAR_FRAME_WORDS; ++i) words[i] = 0;
}
static void scalar_init_frame(
        SourceActor* actor, size_t depth, uint64_t function,
        uint64_t pc, uint64_t epoch, int64_t argument) {
    uint64_t* f = scalar_frame(actor, depth);
    f[0] = SOURCE_SCALAR_FRAME_MAGIC;
    f[1] = actor->id;
    f[2] = epoch;
    f[3] = function;
    f[4] = pc;
    f[5] = 0;
    f[6] = scalar_bits(argument);
    f[7] = SOURCE_SCALAR_TAG_I64;
}
static int scalar_push(uint64_t* frame, uint64_t tag, uint64_t bits) {
    const uint64_t sp = frame[5];
    if ((tag != SOURCE_SCALAR_TAG_I64
            && tag != SOURCE_SCALAR_TAG_BOOL)
        || (tag == SOURCE_SCALAR_TAG_BOOL && bits > 1)
        || sp >= ORES_SCALAR_MAX_OPERAND_SLOTS)
        return 0;
    frame[16 + 2 * sp] = tag;
    frame[17 + 2 * sp] = bits;
    frame[5] = sp + 1;
    return 1;
}
static int scalar_pop(
        uint64_t* frame, uint64_t expected, uint64_t* result) {
    const uint64_t sp = frame[5];
    if (!sp || sp > ORES_SCALAR_MAX_OPERAND_SLOTS) return 0;
    const size_t pos = 16 + 2 * (size_t)(sp - 1);
    if (frame[pos] != expected
            || (expected == SOURCE_SCALAR_TAG_BOOL && frame[pos + 1] > 1))
        return 0;
    *result = frame[pos + 1];
    frame[pos] = 0;
    frame[pos + 1] = 0;
    frame[5] = sp - 1;
    return 1;
}
static int scalar_preflight(const OresActorScalarProgram* program) {
    if (!program || !program->function_entries || !program->instructions
        || !program->function_count
        || program->function_count > ORES_SCALAR_MAX_FUNCTIONS
        || !program->instruction_count
        || program->instruction_count > ORES_SCALAR_MAX_INSTRUCTIONS
        || program->root_function >= program->function_count
        || program->function_entries[0] != 0)
        return 0;
    for (uint64_t function = 0; function < program->function_count; ++function) {
        const uint64_t begin = program->function_entries[function];
        const uint64_t end = function + 1 < program->function_count
            ? program->function_entries[function + 1]
            : program->instruction_count;
        if (begin >= end || end > program->instruction_count) return 0;
        const uint64_t last = program->instructions[end - 1].opcode;
        if (last != ORES_SCALAR_RETURN
                && last != ORES_SCALAR_TAIL_CALL)
            return 0;
        for (uint64_t i = begin; i < end; ++i) {
            const OresActorScalarInstruction ins = program->instructions[i];
            switch (ins.opcode) {
                case ORES_SCALAR_PUSH_I64:
                    break;
                case ORES_SCALAR_LOAD_ARG:
                case ORES_SCALAR_ADD:
                case ORES_SCALAR_SUB:
                case ORES_SCALAR_MUL:
                case ORES_SCALAR_EQ:
                case ORES_SCALAR_NE:
                case ORES_SCALAR_LT:
                case ORES_SCALAR_LE:
                case ORES_SCALAR_GT:
                case ORES_SCALAR_GE:
                case ORES_SCALAR_NOT:
                case ORES_SCALAR_RETURN:
                    if (ins.immediate) return 0;
                    break;
                case ORES_SCALAR_LOAD_LOCAL:
                case ORES_SCALAR_STORE_LOCAL:
                    if (ins.immediate < 0
                            || ins.immediate >= ORES_SCALAR_MAX_LOCAL_SLOTS)
                        return 0;
                    break;
                case ORES_SCALAR_BRANCH_FALSE:
                    if (ins.immediate < 0
                            || (uint64_t)ins.immediate < begin
                            || (uint64_t)ins.immediate >= end)
                        return 0;
                    break;
                case ORES_SCALAR_CALL:
                case ORES_SCALAR_TAIL_CALL:
                    if (ins.immediate < 0
                            || (uint64_t)ins.immediate >= program->function_count)
                        return 0;
                    break;
                default:
                    return 0;
            }
        }
    }
    return 1;
}

int oreslang_source_actor_scalar_vm_execute(
        const OresActorScalarProgram* program,
        int64_t argument, int64_t* result) {
    if (!result) return ORES_SCALAR_INVALID_FRAME;
    *result = 0;
    SourceActor* actor = current_source_frame_actor;
    if (!source_scalar_receiver || !actor || actor->magic != SOURCE_ACTOR_MAGIC
            || !actor->frame_words || !actor->frame_domain
            || !actor->frame_epoch
            || atomic_load_explicit(&actor->frame_active,
                memory_order_acquire) != 1)
        return ORES_SCALAR_INVALID_FRAME;
    if (atomic_load_explicit(&actor->frame_vm_error,
            memory_order_acquire) != ORES_SCALAR_OK)
        return ORES_SCALAR_INVALID_FRAME;
    int expected_vm_active = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &actor->frame_vm_active, &expected_vm_active, 1,
            memory_order_acq_rel, memory_order_acquire)) {
        /* An accidental nested interpreter call must not overwrite a live
         * parent PC/locals frame. Poison this actor, not the carrier. */
        atomic_store_explicit(&actor->frame_vm_error,
            ORES_SCALAR_INVALID_FRAME, memory_order_release);
        return ORES_SCALAR_INVALID_FRAME;
    }
    int status = ORES_SCALAR_INVALID_PROGRAM;
    if (!scalar_preflight(program)) {
        atomic_store_explicit(&actor->frame_vm_error,
            status, memory_order_release);
        atomic_store_explicit(&actor->frame_vm_active, 0,
            memory_order_release);
        return status;
    }
    const uint64_t epoch = actor->frame_epoch;
    size_t depth = 1;
    uint64_t peak_frames = 1;
    uint64_t executed = 0;
    uint64_t tails = 0;
    uint64_t calls = 0;
    scalar_init_frame(actor, 0, program->root_function,
        program->function_entries[program->root_function],
        epoch, argument);
    status = ORES_SCALAR_INVALID_FRAME;
    while (executed < SOURCE_SCALAR_MAX_FUEL) {
        uint64_t* frame = scalar_frame(actor, depth - 1);
        if (frame[0] != SOURCE_SCALAR_FRAME_MAGIC
                || frame[1] != actor->id || frame[2] != epoch
                || frame[7] != SOURCE_SCALAR_TAG_I64
                || frame[3] >= program->function_count
                || frame[5] > ORES_SCALAR_MAX_OPERAND_SLOTS)
            goto cleanup;
        const uint64_t function = frame[3];
        const uint64_t first = program->function_entries[function];
        const uint64_t limit = function + 1 < program->function_count
            ? program->function_entries[function + 1]
            : program->instruction_count;
        const uint64_t pc = frame[4];
        if (pc < first || pc >= limit) goto cleanup;
        const OresActorScalarInstruction ins = program->instructions[pc];
        uint64_t lhs = 0, rhs = 0;
        ++executed;
        frame[4] = pc + 1;
        switch (ins.opcode) {
            case ORES_SCALAR_PUSH_I64:
                if (!scalar_push(frame, SOURCE_SCALAR_TAG_I64,
                        scalar_bits(ins.immediate))) goto cleanup;
                break;
            case ORES_SCALAR_LOAD_ARG:
                if (!scalar_push(frame, SOURCE_SCALAR_TAG_I64, frame[6]))
                    goto cleanup;
                break;
            case ORES_SCALAR_LOAD_LOCAL: {
                const size_t position = 8 + 2 * (size_t)ins.immediate;
                if (frame[position] != SOURCE_SCALAR_TAG_I64
                    || !scalar_push(frame, SOURCE_SCALAR_TAG_I64,
                                    frame[position + 1])) goto cleanup;
                break;
            }
            case ORES_SCALAR_STORE_LOCAL: {
                const size_t position = 8 + 2 * (size_t)ins.immediate;
                if (frame[position] || !scalar_pop(frame,
                        SOURCE_SCALAR_TAG_I64, &rhs)) goto cleanup;
                frame[position] = SOURCE_SCALAR_TAG_I64;
                frame[position + 1] = rhs;
                break;
            }
            case ORES_SCALAR_ADD:
            case ORES_SCALAR_SUB:
            case ORES_SCALAR_MUL:
            case ORES_SCALAR_EQ:
            case ORES_SCALAR_NE:
            case ORES_SCALAR_LT:
            case ORES_SCALAR_LE:
            case ORES_SCALAR_GT:
            case ORES_SCALAR_GE: {
                if (!scalar_pop(frame, SOURCE_SCALAR_TAG_I64, &rhs)
                        || !scalar_pop(frame, SOURCE_SCALAR_TAG_I64, &lhs))
                    goto cleanup;
                uint64_t value = 0;
                uint64_t tag = SOURCE_SCALAR_TAG_I64;
                switch (ins.opcode) {
                    case ORES_SCALAR_ADD: value = lhs + rhs; break;
                    case ORES_SCALAR_SUB: value = lhs - rhs; break;
                    case ORES_SCALAR_MUL: value = lhs * rhs; break;
                    case ORES_SCALAR_EQ: value = (lhs == rhs); tag = SOURCE_SCALAR_TAG_BOOL; break;
                    case ORES_SCALAR_NE: value = (lhs != rhs); tag = SOURCE_SCALAR_TAG_BOOL; break;
                    case ORES_SCALAR_LT: value = (scalar_signed(lhs) < scalar_signed(rhs)); tag = SOURCE_SCALAR_TAG_BOOL; break;
                    case ORES_SCALAR_LE: value = (scalar_signed(lhs) <= scalar_signed(rhs)); tag = SOURCE_SCALAR_TAG_BOOL; break;
                    case ORES_SCALAR_GT: value = (scalar_signed(lhs) > scalar_signed(rhs)); tag = SOURCE_SCALAR_TAG_BOOL; break;
                    case ORES_SCALAR_GE: value = (scalar_signed(lhs) >= scalar_signed(rhs)); tag = SOURCE_SCALAR_TAG_BOOL; break;
                    default: break;
                }
                if (!scalar_push(frame, tag, value)) goto cleanup;
                break;
            }
            case ORES_SCALAR_NOT:
                if (!scalar_pop(frame, SOURCE_SCALAR_TAG_BOOL, &rhs)
                    || !scalar_push(frame, SOURCE_SCALAR_TAG_BOOL,
                        rhs == 0)) goto cleanup;
                break;
            case ORES_SCALAR_BRANCH_FALSE:
                if (!scalar_pop(frame, SOURCE_SCALAR_TAG_BOOL, &rhs))
                    goto cleanup;
                if (!rhs) frame[4] = (uint64_t)ins.immediate;
                break;
            case ORES_SCALAR_CALL:
            case ORES_SCALAR_TAIL_CALL: {
                if (!scalar_pop(frame, SOURCE_SCALAR_TAG_I64, &rhs))
                    goto cleanup;
                const uint64_t target = (uint64_t)ins.immediate;
                if (ins.opcode == ORES_SCALAR_TAIL_CALL) {
                    /* Tail transfers replace exactly one activation; any
                     * abandoned operands indicate corrupted lexical cleanup. */
                    if (frame[5] != 0) goto cleanup;
                    scalar_clear_frame(actor, depth - 1);
                    scalar_init_frame(actor, depth - 1, target,
                        program->function_entries[target],
                        epoch, scalar_signed(rhs));
                    ++tails;
                } else {
                    if (depth == ORES_SCALAR_MAX_FRAMES) {
                        status = ORES_SCALAR_FRAME_QUOTA;
                        goto cleanup;
                    }
                    scalar_init_frame(actor, depth, target,
                        program->function_entries[target],
                        epoch, scalar_signed(rhs));
                    ++depth;
                    if (peak_frames < depth) peak_frames = depth;
                    ++calls;
                }
                break;
            }
            case ORES_SCALAR_RETURN: {
                if (!scalar_pop(frame, SOURCE_SCALAR_TAG_I64, &rhs)
                        || frame[5] != 0) goto cleanup;
                scalar_clear_frame(actor, depth - 1);
                --depth;
                if (!depth) {
                    *result = scalar_signed(rhs);
                    status = ORES_SCALAR_OK;
                    goto cleanup;
                }
                if (!scalar_push(scalar_frame(actor, depth - 1),
                        SOURCE_SCALAR_TAG_I64, rhs)) goto cleanup;
                break;
            }
            default:
                goto cleanup;
        }
        /* Only one comparatively expensive cancellation/actor-state probe
         * per 256 dispatched instructions. Do not poll scheduler/clock or
         * acquire mutexes on the ordinary opcode fast path. */
        if ((executed & (SOURCE_SCALAR_CHECK_INTERVAL - 1u)) == 0) {
            atomic_fetch_add_explicit(&actor->frame_vm_checkpoints,
                1, memory_order_release);
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
            /* The only test-only carrier pause is behind a compile flag;
             * production builds never park a carrier here. */
            if (atomic_load_explicit(&test_hold_scalar_checkpoint,
                    memory_order_acquire)) {
                atomic_store_explicit(&test_scalar_checkpoint_entered, 1,
                    memory_order_release);
                while (atomic_load_explicit(&test_hold_scalar_checkpoint,
                            memory_order_acquire)
                        && !atomic_load_explicit(&actor->stop_requested,
                            memory_order_acquire))
                    sched_yield();
            }
#endif
            /* A synthesized nested interpreter entry is a deliberate
             * negative mutation. The inner call must fail BEFORE touching
             * the parent's frame, and the outer call must fail-stop. */
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
            if (atomic_exchange_explicit(&test_inject_nested_scalar_vm, 0,
                    memory_order_acq_rel)) {
                int64_t nested_result = -1;
                const int nested_status =
                    oreslang_source_actor_scalar_vm_execute(
                        program, 0, &nested_result);
                ensure(nested_status == ORES_SCALAR_INVALID_FRAME
                    && nested_result == 0);
            }
#endif
            if (atomic_load_explicit(&actor->stop_requested,
                    memory_order_acquire)) {
                status = ORES_SCALAR_CANCELLED;
                goto cleanup;
            }
            if (atomic_load_explicit(&actor->frame_vm_error,
                    memory_order_acquire) != ORES_SCALAR_OK)
                goto cleanup;
        }
    }
    status = ORES_SCALAR_FUEL_EXHAUSTED;
cleanup:
    while (depth) scalar_clear_frame(actor, --depth);
    /* Runtime receipts count actually dispatched scalar instructions only.
     * Quotas, invalid tags and fuel failure are actor-local terminal errors. */
    atomic_fetch_add_explicit(&actor->frame_vm_steps,
        executed, memory_order_relaxed);
    atomic_fetch_add_explicit(&actor->frame_vm_tail_calls,
        tails, memory_order_relaxed);
    atomic_fetch_add_explicit(&actor->frame_vm_non_tail_calls,
        calls, memory_order_relaxed);
    /* One VM owns this actor turn. Peak is max, not an additive charge. */
    uint_fast64_t old_peak = atomic_load_explicit(
        &actor->frame_vm_peak_frames, memory_order_relaxed);
    while (old_peak < peak_frames &&
           !atomic_compare_exchange_weak_explicit(
               &actor->frame_vm_peak_frames, &old_peak, peak_frames,
               memory_order_relaxed, memory_order_relaxed)) { }
    if (status == ORES_SCALAR_OK &&
            atomic_load_explicit(&actor->frame_vm_error,
                memory_order_acquire) != ORES_SCALAR_OK)
        status = ORES_SCALAR_INVALID_FRAME;
    if (status != ORES_SCALAR_OK) {
        *result = 0;
        atomic_store_explicit(&actor->frame_vm_error,
            status, memory_order_release);
    }
    atomic_store_explicit(&actor->frame_vm_active, 0,
        memory_order_release);
    return status;
}


/* Trusted compiler-generated, *synchronous* native actor-frame ABI.
 * The physical worker token is never sent to the guest. Carrier and actor
 * identity are checked by NativeActorLogicalFramesV1 on every operation.
 * This first scalar source profile does not suspend or migrate in a handler.
 */
static _Thread_local SourceActor* frame_actor;
static _Thread_local OresLogicalTurnV1 frame_turn;
static _Thread_local OresLogicalFrameV1 frame_handle;
static _Thread_local int frame_active;
static _Thread_local int frame_faulted;

static int reject_compiled_frame(void) {
    frame_faulted = 1;
    if (frame_actor) {
        atomic_store_explicit(&frame_actor->logical_frame_failed, 1, memory_order_release);
        atomic_store_explicit(&frame_actor->failure_code,
                              ORES_SOURCE_ACTOR_FAILURE_FRAME, memory_order_release);
    }
    return 0;
}

/* One compiled scalar receiver frame (64-byte preallocated slot) per turn.
 * These are not a guest FFI: they are emitted only by LLVM AOT actor handlers.
 * Ref32/ActorRef never carry the private frame store or physical turn token.
 */
int oreslang_source_actor_frame_push(void) {
    if (!frame_actor || frame_faulted || frame_active) return reject_compiled_frame();
    if (!ores_logical_frames_v1_push(frame_actor->logical_frames,
                                    frame_turn, &frame_handle))
        return reject_compiled_frame();
    frame_active = 1;
    return 1;
}
int oreslang_source_actor_frame_store_i64(int64_t value) {
    if (!frame_actor || !frame_active || frame_faulted ||
        !ores_logical_frames_v1_write(frame_actor->logical_frames,
                                     frame_handle, 0, &value, sizeof(value)))
        return reject_compiled_frame();
    return 1;
}
int oreslang_source_actor_frame_load_i64(int64_t* out) {
    if (!frame_actor || !frame_active || frame_faulted || !out ||
        !ores_logical_frames_v1_read(frame_actor->logical_frames,
                                    frame_handle, 0, out, sizeof(*out)))
        return reject_compiled_frame();
    return 1;
}
int oreslang_source_actor_frame_pop(void) {
    if (!frame_actor || !frame_active || frame_faulted ||
        !ores_logical_frames_v1_pop(frame_actor->logical_frames, frame_handle))
        return reject_compiled_frame();
    frame_active = 0;
    frame_handle = (OresLogicalFrameV1){0};
    return 1;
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
    int old_cancel_state;
    ensure(pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_cancel_state) == 0);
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
    ensure(pthread_setcancelstate(old_cancel_state, NULL) == 0);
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

#ifdef ORESLANG_SOURCE_ACTOR_TESTING
uint64_t oreslang_source_actor_test_processed(void* opaque) {
    SourceActor* instance = (SourceActor*)opaque;
    if (!instance || instance->magic != SOURCE_ACTOR_MAGIC)
        return UINT64_MAX;
    return atomic_load_explicit(
        &instance->processed, memory_order_acquire);
}
#endif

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
    if (instance->frame_words) source_frame_enter(instance, turn, 0);
    instance->constructor(instance->heap, turn.domain, turn.epoch);
    if (instance->frame_words) source_frame_leave(instance, turn);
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
    if (ores_logical_frames_v1_begin(actor->logical_frames, actor->id, 1, &logical)
        && ores_logical_frames_v1_push(actor->logical_frames, logical, &pending.frame)
        && ores_logical_frames_v1_retain(actor->logical_frames, pending.frame,
            ORES_LOGICAL_FRAME_PIN_V1, &pending.continuation_pin)
        && ores_native_vm_actor_reserve_wake(group.vm, ORES_NATIVE_VM_MAIN,
            actor->ref, actor->ref, 1, logical.generation,
            SOURCE_ACTOR_BOOTSTRAP_CODE_GENERATION, logical.generation, &pending.wake)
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
            SOURCE_ACTOR_BOOTSTRAP_CODE_GENERATION, pending->next_step, &timer))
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
    if (pending->next_step < actor->task_step_count) {
        const OresSourceActorTaskStep step = actor->task_steps[pending->next_step++];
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
    const int ok = actor->task_body(&value);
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

static void resume_child_wait(void* raw, size_t slot,
        OresNativeWakeTicket wake, OresNativeWakeOutcome outcome) {
    ensure(raw == &group && slot != SOURCE_GROUP_ROOT_SLOT);
    SourceActor* actor = lookup(slot);
    const SourceActorAwait pending = actor->awaiting;
    if (!pending.data.execution_id
        || atomic_load_explicit(&actor->stop_requested, memory_order_acquire)) return;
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
    int64_t value = 0;
    if (outcome == ORES_NATIVE_WAKE_READY) {
        ensure(ores_logical_frames_v1_read(
            actor->logical_frames, pending.frame, 0, &value, sizeof(value)));
        value = actor->task_resume(value);
    }
    /* The scalar continuation has returned; no capture destructor is implied. */
    ensure(ores_logical_frames_v1_release(actor->logical_frames, pending.continuation_pin));
    ensure(ores_logical_frames_v1_pop(actor->logical_frames, pending.frame));
    ensure(ores_logical_frames_v1_end(actor->logical_frames, pending.frame.turn));
    actor->awaiting = (SourceActorAwait){0};
    ensure(ores_native_vm_complete_retained_data(group.vm, ORES_NATIVE_VM_MAIN, pending.data));
    finish_message(actor, value,
        outcome == ORES_NATIVE_WAKE_READY ? 0 : ORES_SOURCE_ACTOR_FAILURE_TASK);
}

static int cleanup_child_wait(void* raw, size_t slot, OresNativeRetainedDataTicket ticket) {
    ensure(raw == &group && slot != SOURCE_GROUP_ROOT_SLOT);
    SourceActor* actor = lookup(slot);
    const SourceActorAwait pending = actor->awaiting;
    if (!pending.data.execution_id || pending.data.execution_id != ticket.execution_id
        || pending.data.slot_generation != ticket.slot_generation
        || pending.data.slot != ticket.slot) return 0;
    (void)ores_native_vm_actor_cancel_wake(group.vm, ORES_NATIVE_VM_MAIN, pending.wake);
    if (pending.timer.slot_generation)
        (void)ores_native_vm_actor_abort_transferred_wake(group.vm, ORES_NATIVE_VM_MAIN, pending.timer);
    claim_child_frame(actor, &pending);
    if (!ores_logical_frames_v1_release(actor->logical_frames, pending.continuation_pin)) return 0;
    if (!ores_logical_frames_v1_cancel(actor->logical_frames, pending.frame.turn)) return 0;
    actor->awaiting = (SourceActorAwait){0};
    return 1;
}

static void deliver(void* raw, size_t slot, uint64_t payload) {
    ensure(raw == &group && slot != SOURCE_GROUP_ROOT_SLOT);
    SourceActor* instance = lookup(slot);
    ensure(atomic_load_explicit(
        &instance->initialized, memory_order_acquire) == 1);
    if (instance->task_body) {
        suspend_for_child(instance);
        return;
    }
    ensure(instance->on_message != NULL);
    OresActorTurn turn =
        ores_actor_i64_heap_enter(instance->heap, instance->id, 1);
    OresLogicalTurnV1 logical = {0};
    int64_t result = 0;
    int succeeded = 0;

    /* This scalar ABI serializes source receiver turns on the scheduler lane.
     * A successful native callback can return zero; zero is never our
     * failure sentinel. Admission and frame drop status decide success. */
    if (!atomic_load_explicit(&instance->logical_frame_failed, memory_order_acquire)
        && ores_logical_frames_v1_begin(instance->logical_frames, instance->id, 1, &logical)) {
        frame_actor = instance;
        frame_turn = logical;
        frame_handle = (OresLogicalFrameV1){0};
        frame_active = 0;
        frame_faulted = 0;

        source_frame_enter(instance, turn, 1);
        result = instance->on_message(
            instance->heap, turn.domain, turn.epoch, (int64_t)payload);
        source_frame_leave(instance, turn);

        if (ores_source_sync_commit_allowed(frame_faulted, frame_active,
                atomic_load_explicit(&instance->frame_active, memory_order_acquire),
                atomic_load_explicit(&instance->frame_vm_active, memory_order_acquire),
                atomic_load_explicit(&instance->frame_vm_error, memory_order_acquire) == ORES_SCALAR_OK)
            && ores_logical_frames_v1_end(instance->logical_frames, logical)) {
            succeeded = 1;
        } else {
            /* Cancel owns scrubbing even when the generated receiver forgot
             * to pop or a frame read/write failed. No output from this
             * callback is treated as a successful guest result. */
            atomic_store_explicit(&instance->logical_frame_failed, 1, memory_order_release);
            (void)ores_logical_frames_v1_cancel(instance->logical_frames, logical);
        }
        frame_actor = NULL;
        frame_turn = (OresLogicalTurnV1){0};
        frame_handle = (OresLogicalFrameV1){0};
        frame_active = 0;
        frame_faulted = 0;
    } else {
        atomic_store_explicit(&instance->logical_frame_failed, 1, memory_order_release);
    }
    ores_actor_i64_heap_leave(instance->heap, turn);

    finish_message(instance, result, succeeded ? 0 : ORES_SOURCE_ACTOR_FAILURE_FRAME);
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

static void open_group_locked(void) {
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
}

static SourceActor* spawn_actor(
        OresSourceActorInit constructor,
        OresSourceActorMessage on_message,
        OresSourceActorTaskBody task_body, OresSourceActorTaskResume task_resume,
        uint64_t fields, const OresSourceActorTaskStep* steps, size_t step_count) {
    ensure(constructor != NULL && fields >= 1 && fields <= 4096);
    group_lock();
    if (!group.vm) open_group_locked();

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
    instance->constructor = constructor;
    instance->on_message = on_message;
    instance->task_body = task_body;
    instance->task_resume = task_resume;
    instance->task_steps = steps;
    instance->task_step_count = step_count;
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    atomic_init(&instance->test_timer_arms, 0);
#endif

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
    atomic_init(&instance->frame_active, 0);
    atomic_init(&instance->frame_vm_error, ORES_SCALAR_OK);
    atomic_init(&instance->frame_vm_active, 0);
    atomic_init(&instance->frame_vm_checkpoints, 0);
    atomic_init(&instance->frame_vm_peak_frames, 0);
    atomic_init(&instance->frame_vm_steps, 0);
    atomic_init(&instance->frame_vm_tail_calls, 0);
    atomic_init(&instance->frame_vm_non_tail_calls, 0);

    instance->heap = ores_actor_i64_heap_open(instance->id, 1, fields);
    /* Current native i64 heap is serial. One preallocated turn lane, with
     * reserved depth for future compiler-generated nested synchronous calls. */
    instance->logical_frames = ores_logical_frames_v1_open(instance->id, 1, 1, 16, 64);
    ensure(instance->logical_frames != NULL);
    /* Task receivers never allocate or admit callback scratch. */
    if (on_message) {
        instance->frame_words = (uint64_t*)calloc(SOURCE_ACTOR_FRAME_WORDS, sizeof(uint64_t));
        ensure(instance->frame_words != NULL);
    }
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

void* oreslang_source_actor_spawn(OresSourceActorInit constructor,
        OresSourceActorMessage on_message, uint64_t fields) {
    return spawn_actor(constructor, on_message, NULL, NULL, fields, NULL, 0);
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
    return checked_actor_id(spawn_actor(constructor, on_message, NULL, NULL, fields, NULL, 0));
}

OresSourceActorId oreslang_source_actor_spawn_task_id(OresSourceActorInit constructor,
        OresSourceActorTaskBody body, OresSourceActorTaskResume resume, uint64_t fields) {
    ensure(body && resume);
    return checked_actor_id(spawn_actor(constructor, NULL, body, resume, fields, NULL, 0));
}
OresSourceActorId oreslang_source_actor_spawn_planned_task_id(OresSourceActorInit constructor,
        OresSourceActorTaskBody body, OresSourceActorTaskResume resume, uint64_t fields,
        const OresSourceActorTaskStep* steps, uint64_t step_count) {
    ensure(body && resume && steps && step_count && step_count <= ORES_SOURCE_ACTOR_TASK_MAX_STEPS);
    for (size_t i = 0; i < step_count; ++i)
        ensure(steps[i].kind == ORES_SOURCE_ACTOR_TASK_SLEEP ||
            (steps[i].kind == ORES_SOURCE_ACTOR_TASK_COOPERATE && !steps[i].delay_ns));
    return checked_actor_id(spawn_actor(constructor, NULL, body, resume, fields, steps, (size_t)step_count));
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
#endif

int oreslang_source_actor_try_send_id(
        OresSourceActorId identity, int64_t payload) {
    group_lock();
    SourceActor* actor = lookup_actor_id_locked(identity);
    const int accepted = actor && (actor->on_message || actor->task_body) &&
        ores_native_vm_try_send(
            group.vm, ORES_NATIVE_VM_MAIN, actor->ref, (uint64_t)payload)
            == ORES_NATIVE_SEND_ACCEPTED;
    group_unlock();
    return accepted;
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

int oreslang_source_actor_try_request_stop_id(OresSourceActorId identity) {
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
    }
    group_unlock();
    return accepted;
}

void oreslang_source_actor_request_stop_id(OresSourceActorId identity) {
    const int accepted = oreslang_source_actor_try_request_stop_id(identity);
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
        atomic_load_explicit(&instance->logical_frame_failed, memory_order_acquire));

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
    ensure(failure_code == 0 || failed > 0);
    ensure(terminal.abandoned_control_messages == 0);

    /*
     * get_done parity requires physical quiescence, not a logical stop bit.
     * Reclaim the actor-owned heap only after the VM terminal acknowledgement.
     */
    ensure(ores_source_reclaim_allowed(
        ores_native_vm_poll_done(group.vm, ORES_NATIVE_VM_MAIN, instance->ref),
        instance->awaiting.data.execution_id != 0,
        atomic_load_explicit(&instance->frame_active, memory_order_acquire),
        atomic_load_explicit(&instance->frame_vm_active, memory_order_acquire)));
    /* Close checks every logical retention obligation before heap retirement. */
    ensure(ores_logical_frames_v1_close(instance->logical_frames));
    ores_actor_i64_heap_retire(instance->heap);
    ensure(ores_actor_i64_heap_try_destroy(instance->heap));
    if (instance->frame_words) {
        volatile uint64_t* frame = (volatile uint64_t*)instance->frame_words;
        for (size_t i = 0; i < SOURCE_ACTOR_FRAME_WORDS; ++i) frame[i] = 0;
        free(instance->frame_words);
        instance->frame_words = NULL;
#ifdef ORESLANG_SOURCE_ACTOR_TESTING
    fprintf(stderr,
        "SOURCE_ACTOR_FRAME_RETIRE_VERIFIED actor=%llu bytes=65536 high_water=%llu slot_calls=%llu released=1\n",
        (unsigned long long)instance->id,
        (unsigned long long)instance->frame_high_water,
        (unsigned long long)instance->frame_slot_calls);
    fprintf(stderr,
        "SOURCE_ACTOR_SCALAR_VM_VERIFIED actor=%llu steps=%llu tail_calls=%llu non_tail_calls=%llu peak_frames=%llu checkpoints=%llu error=%d\n",
        (unsigned long long)instance->id,
        (unsigned long long)atomic_load_explicit(
            &instance->frame_vm_steps, memory_order_acquire),
        (unsigned long long)atomic_load_explicit(
            &instance->frame_vm_tail_calls, memory_order_acquire),
        (unsigned long long)atomic_load_explicit(
            &instance->frame_vm_non_tail_calls, memory_order_acquire),
        (unsigned long long)atomic_load_explicit(
            &instance->frame_vm_peak_frames, memory_order_acquire),
        (unsigned long long)atomic_load_explicit(
            &instance->frame_vm_checkpoints, memory_order_acquire),
        atomic_load_explicit(&instance->frame_vm_error,
            memory_order_acquire));
#endif
    }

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
    group.actors[slot] = NULL;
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

        ensure(ores_native_vm_close(group.vm));
        group.vm = NULL;
        group.root_ref = (OresNativeActorRef){0, 0, 0};

        ensure(ores_native_continuation_store_close(group.continuations));
        group.continuations = NULL;
        ensure(ores_native_execution_context_store_close(group.executions));
        group.executions = NULL;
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
