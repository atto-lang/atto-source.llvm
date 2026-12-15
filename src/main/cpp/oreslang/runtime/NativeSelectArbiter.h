#pragma once

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "oreslang/runtime/NativeSelectToken.h"

/*
 * One bounded, one-shot heterogeneous select arbitration cell.
 *
 * The owner keeps this object in runtime-owned storage until active_tokens is
 * zero. Sources keep only OresNativeSelectToken values; no source callback may
 * execute guest code while committing this cell.
 *
 * winner:
 *   0          => OPEN
 *   UINT64_MAX => SEALED with no winner
 *   arm + 1    => committed winner
 */
enum { ORES_NATIVE_SELECT_MAX_ARMS = 64 };
#define ORES_NATIVE_SELECT_WINNER_SEALED UINT64_MAX
#define ORES_NATIVE_SELECT_WINNER_REARMING (UINT64_MAX - UINT64_C(1))

typedef enum {
    ORES_NATIVE_SELECT_INVALID = 0,
    ORES_NATIVE_SELECT_WON = 1,
    ORES_NATIVE_SELECT_LOST = 2,
    ORES_NATIVE_SELECT_SEALED = 3
} OresNativeSelectCommitResult;

typedef enum {
    ORES_NATIVE_SELECT_ARM_EMPTY = 0,
    ORES_NATIVE_SELECT_ARM_REGISTERING = 1,
    ORES_NATIVE_SELECT_ARM_REGISTERED = 2,
    /* Ownership transferred to one runtime source implementation. Generic
     * coordinator commit/detach APIs no longer have authority over this arm. */
    ORES_NATIVE_SELECT_ARM_BOUND = 3,
    ORES_NATIVE_SELECT_ARM_COMMITTING = 4,
    ORES_NATIVE_SELECT_ARM_COMMITTED = 5,
    ORES_NATIVE_SELECT_ARM_DETACHED = 6
} OresNativeSelectArmState;

typedef struct OresNativeSelectArbiter {
    atomic_uint_fast64_t generation;
    atomic_uint_fast64_t winner;
    /* One arbitration word: transient operation pins plus persistent token/
     * wake pins. SIZE_MAX is exclusive reset authority, never a count. */
    atomic_size_t generation_entries;
    atomic_size_t active_tokens;
    /* Physical continuation/wake loans fence generation reuse even after
     * every source registration token has logically retired. */
    atomic_size_t active_physical_loans;
    atomic_size_t arm_count;
    struct {
        atomic_uint_fast64_t generation;
        atomic_uint state;
    } arms[ORES_NATIVE_SELECT_MAX_ARMS];
} OresNativeSelectArbiter;

static inline int ores_native_select_arbiter_init(
        OresNativeSelectArbiter* arbiter,
        uint64_t generation,
        size_t arm_count) {
    if (!arbiter || !generation || generation == UINT64_MAX
            || !arm_count || arm_count > ORES_NATIVE_SELECT_MAX_ARMS)
        return 0;
    atomic_init(&arbiter->generation, generation);
    atomic_init(&arbiter->winner, UINT64_C(0));
    atomic_init(&arbiter->generation_entries, (size_t)0);
    atomic_init(&arbiter->active_tokens, (size_t)0);
    atomic_init(&arbiter->active_physical_loans, (size_t)0);
    atomic_init(&arbiter->arm_count, arm_count);
    for (size_t i = 0; i < ORES_NATIVE_SELECT_MAX_ARMS; ++i) {
        atomic_init(&arbiter->arms[i].generation, UINT64_C(0));
        atomic_init(&arbiter->arms[i].state, ORES_NATIVE_SELECT_ARM_EMPTY);
    }
    return 1;
}

/* Shared entry must precede any generation-specific mutation. Persistent
 * pins keep the gate nonzero until each token/physical loan is retired.
 * A valid mandatory retirement cannot encounter exclusive reset.
 * Count overflow is an invariant violation, not a silently lost release. */
static inline int ores_native_select_entry_pin(OresNativeSelectArbiter* arbiter) {
    if (!arbiter) return 0;
    size_t current = atomic_load_explicit(&arbiter->generation_entries,
        memory_order_acquire);
    while (current != SIZE_MAX) {
        if (current == SIZE_MAX - 1) abort();
        if (atomic_compare_exchange_weak_explicit(&arbiter->generation_entries,
                &current, current + 1, memory_order_acq_rel, memory_order_acquire))
            return 1;
    }
    return 0;
}
static inline void ores_native_select_entry_unpin(OresNativeSelectArbiter* arbiter) {
    const size_t before = atomic_fetch_sub_explicit(&arbiter->generation_entries,
        (size_t)1, memory_order_acq_rel);
    if (before == 0 || before == SIZE_MAX) abort();
}
static inline void ores_native_select_retire_token_pinned(OresNativeSelectArbiter* arbiter) {
    if (!atomic_fetch_sub_explicit(&arbiter->active_tokens, (size_t)1,
            memory_order_acq_rel)) abort();
    ores_native_select_entry_unpin(arbiter); /* persistent pin */
}

static inline int ores_native_select_arbiter_rearm_exclusive(
        OresNativeSelectArbiter* arbiter,
        uint64_t generation,
        size_t arm_count) {
    if (!arbiter || !generation || generation == UINT64_MAX
            || !arm_count || arm_count > ORES_NATIVE_SELECT_MAX_ARMS
            || atomic_load_explicit(
                &arbiter->active_tokens, memory_order_acquire) != 0
            || atomic_load_explicit(
                &arbiter->active_physical_loans, memory_order_acquire) != 0)
        return 0;
    const uint64_t prior_generation = atomic_load_explicit(
        &arbiter->generation, memory_order_acquire);
    /*
     * Selection generations are capabilities, not caller labels. Never allow
     * an older value to be reused after it may have escaped in a stale token.
     * Exhaustion is therefore fail-closed rather than wrap/recycle.
     */
    if (!prior_generation || generation <= prior_generation)
        return 0;

    /*
     * A new generation may start only after the previous operation is
     * terminal. Claim a private REARMING sentinel before touching arm state;
     * registration first observes winner and therefore cannot enter while
     * reset is in progress.
     *
     * Rearm is still owner/finalizer authority: the owner calls it only after
     * the prior commit/seal routine itself has returned.
     */
    uint_fast64_t terminal = atomic_load_explicit(
        &arbiter->winner, memory_order_acquire);
    if (terminal == 0
            || terminal == ORES_NATIVE_SELECT_WINNER_REARMING)
        return 0;
    if (!atomic_compare_exchange_strong_explicit(
            &arbiter->winner,
            &terminal,
            (uint_fast64_t)ORES_NATIVE_SELECT_WINNER_REARMING,
            memory_order_acq_rel,
            memory_order_acquire))
        return 0;
    if (atomic_load_explicit(
            &arbiter->active_tokens, memory_order_acquire) != 0
            || atomic_load_explicit(
                &arbiter->active_physical_loans, memory_order_acquire) != 0) {
        atomic_store_explicit(
            &arbiter->winner, terminal, memory_order_release);
        return 0;
    }

    atomic_store_explicit(
        &arbiter->arm_count, arm_count, memory_order_relaxed);
    atomic_store_explicit(
        &arbiter->generation, generation, memory_order_relaxed);
    for (size_t i = 0; i < ORES_NATIVE_SELECT_MAX_ARMS; ++i)
        atomic_store_explicit(
            &arbiter->arms[i].state,
            ORES_NATIVE_SELECT_ARM_EMPTY,
            memory_order_relaxed);

    /* Release publication of OPEN makes the reset generation/arm metadata
     * visible to the next registering thread. */
    atomic_store_explicit(
        &arbiter->winner, UINT64_C(0), memory_order_release);
    return 1;
}

/*
 * Retain one generation-scoped physical continuation/wake loan. The retain is
 * lock-free; a transient entry excludes reset while the persistent loan pin
 * is installed. Retain defensive generation/winner rechecks.
 */
static inline int ores_native_select_arbiter_rearm(
        OresNativeSelectArbiter* arbiter, uint64_t generation, size_t arm_count) {
    if (!arbiter) return 0;
    size_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&arbiter->generation_entries,
            &expected, SIZE_MAX, memory_order_acq_rel, memory_order_acquire))
        return 0;
    const int result = ores_native_select_arbiter_rearm_exclusive(
        arbiter, generation, arm_count);
    atomic_store_explicit(&arbiter->generation_entries, (size_t)0,
        memory_order_release);
    return result;
}

static inline int ores_native_select_retain_physical_loan_pinned(
        OresNativeSelectArbiter* arbiter,
        uint64_t generation) {
    if (!arbiter || !generation || generation == UINT64_MAX
            || atomic_load_explicit(
                &arbiter->generation, memory_order_acquire) != generation
            || atomic_load_explicit(
                &arbiter->winner, memory_order_acquire) != 0)
        return 0;

    if (!ores_native_select_entry_pin(arbiter)) abort(); /* persistent loan */
    atomic_fetch_add_explicit(
        &arbiter->active_physical_loans, (size_t)1, memory_order_acq_rel);

    if (atomic_load_explicit(
            &arbiter->generation, memory_order_acquire) != generation
            || atomic_load_explicit(
                &arbiter->winner, memory_order_acquire)
                == ORES_NATIVE_SELECT_WINNER_REARMING) {
        atomic_fetch_sub_explicit(
            &arbiter->active_physical_loans, (size_t)1,
            memory_order_acq_rel);
        ores_native_select_entry_unpin(arbiter);
        return 0;
    }
    return 1;
}

static inline int ores_native_select_release_physical_loan_pinned(
        OresNativeSelectArbiter* arbiter,
        uint64_t generation) {
    if (!arbiter || !generation
            || atomic_load_explicit(
                &arbiter->generation, memory_order_acquire) != generation)
        return 0;
    size_t current = atomic_load_explicit(
        &arbiter->active_physical_loans, memory_order_acquire);
    while (current != 0) {
        if (atomic_compare_exchange_weak_explicit(
                &arbiter->active_physical_loans,
                &current,
                current - 1,
                memory_order_acq_rel,
                memory_order_acquire)) {
            ores_native_select_entry_unpin(arbiter); /* persistent loan */
            return 1;
        }
    }
    return 0;
}

static inline int ores_native_select_retain_physical_loan(OresNativeSelectArbiter* arbiter, uint64_t generation) {
    if (!ores_native_select_entry_pin(arbiter)) return 0;
    const int result = ores_native_select_retain_physical_loan_pinned(arbiter, generation);
    ores_native_select_entry_unpin(arbiter);
    return result;
}

static inline int ores_native_select_release_physical_loan(OresNativeSelectArbiter* arbiter, uint64_t generation) {
    if (!ores_native_select_entry_pin(arbiter)) return 0;
    const int result = ores_native_select_release_physical_loan_pinned(arbiter, generation);
    ores_native_select_entry_unpin(arbiter);
    return result;
}

static inline size_t ores_native_select_active_physical_loans(
        const OresNativeSelectArbiter* arbiter) {
    return arbiter
        ? atomic_load_explicit(
            &arbiter->active_physical_loans, memory_order_acquire)
        : 0;
}

static inline int ores_native_select_register_pinned(
        OresNativeSelectArbiter* arbiter,
        uint64_t arm,
        OresNativeSelectToken* out) {
    if (out) *out = (OresNativeSelectToken){0};
    if (!arbiter || !out)
        return 0;

    /*
     * Acquire OPEN first. Rearm publishes generation + arm_count + reset arm
     * state before its release-store of winner=OPEN. Reading arm_count before
     * this acquire can observe the prior generation's bound and admit an arm
     * which does not exist in the newly opened generation.
     */
    if (atomic_load_explicit(
            &arbiter->winner, memory_order_acquire) != 0)
        return 0;
    const uint64_t selection_generation = atomic_load_explicit(
        &arbiter->generation, memory_order_acquire);
    const size_t selection_arm_count = atomic_load_explicit(
        &arbiter->arm_count, memory_order_acquire);
    if (!selection_generation || selection_generation == UINT64_MAX
            || arm >= selection_arm_count)
        return 0;

#ifdef ORES_NATIVE_SELECT_TEST_ENTRY_HOOK
    ORES_NATIVE_SELECT_TEST_ENTRY_HOOK(arbiter, 1);
#endif
    if (!ores_native_select_entry_pin(arbiter)) abort(); /* persistent token */
    unsigned expected = ORES_NATIVE_SELECT_ARM_EMPTY;
    if (!atomic_compare_exchange_strong_explicit(
            &arbiter->arms[arm].state,
            &expected,
            ORES_NATIVE_SELECT_ARM_REGISTERING,
            memory_order_acq_rel,
            memory_order_acquire)) {
        ores_native_select_entry_unpin(arbiter);
        return 0;
    }
#ifdef ORES_NATIVE_SELECT_TEST_ENTRY_HOOK
    ORES_NATIVE_SELECT_TEST_ENTRY_HOOK(arbiter, 2);
#endif

    atomic_fetch_add_explicit(
        &arbiter->active_tokens, (size_t)1, memory_order_acq_rel);

    /*
     * Seal may have raced the initial OPEN observation. The transient entry
     * pin excludes reset before claim/accounting, and the persistent pin
     * excludes reset until the token retires. Retain defensive generation
     * and bound revalidation.
     */
    if (atomic_load_explicit(
            &arbiter->winner, memory_order_acquire) != 0
            || atomic_load_explicit(
                &arbiter->generation, memory_order_acquire)
                != selection_generation
            || arm >= atomic_load_explicit(
                &arbiter->arm_count, memory_order_acquire)) {
        atomic_store_explicit(
            &arbiter->arms[arm].state,
            ORES_NATIVE_SELECT_ARM_DETACHED,
            memory_order_release);
        ores_native_select_retire_token_pinned(arbiter);
        return 0;
    }

    uint_fast64_t arm_generation = atomic_load_explicit(
        &arbiter->arms[arm].generation, memory_order_relaxed);
    if (arm_generation == UINT64_MAX) {
        atomic_store_explicit(
            &arbiter->arms[arm].state,
            ORES_NATIVE_SELECT_ARM_DETACHED,
            memory_order_release);
        ores_native_select_retire_token_pinned(arbiter);
        return 0;
    }
    ++arm_generation;
    atomic_store_explicit(
        &arbiter->arms[arm].generation,
        arm_generation,
        memory_order_release);
    atomic_store_explicit(
        &arbiter->arms[arm].state,
        ORES_NATIVE_SELECT_ARM_REGISTERED,
        memory_order_release);

    *out = (OresNativeSelectToken){
        .arbiter = arbiter,
        .selection_generation = selection_generation,
        .arm_generation = arm_generation,
        .arm = arm
    };

    /* Seal/winner may have raced the final registration publication. */
    if (atomic_load_explicit(
            &arbiter->winner, memory_order_acquire) != 0
            || atomic_load_explicit(
                &arbiter->generation, memory_order_acquire)
                != selection_generation) {
        unsigned registered = ORES_NATIVE_SELECT_ARM_REGISTERED;
        if (atomic_compare_exchange_strong_explicit(
                &arbiter->arms[arm].state,
                &registered,
                ORES_NATIVE_SELECT_ARM_DETACHED,
                memory_order_acq_rel,
                memory_order_acquire))
            ores_native_select_retire_token_pinned(arbiter);
        *out = (OresNativeSelectToken){0};
        return 0;
    }
    return 1;
}

static inline int ores_native_select_register(OresNativeSelectArbiter* arbiter,
        uint64_t arm, OresNativeSelectToken* out) {
    if (out) *out = (OresNativeSelectToken){0};
    if (!ores_native_select_entry_pin(arbiter)) return 0;
    const int result = ores_native_select_register_pinned(arbiter, arm, out);
    ores_native_select_entry_unpin(arbiter);
    return result;
}

/* Identity and REGISTERED state are distinct from whether arbitration is OPEN.
 * A source handoff must still retire a valid registered loser after a winner. */
static inline int ores_native_select_token_registration_identity_pinned(
        OresNativeSelectToken token) {
    if (!token.arbiter || !token.selection_generation
            || !token.arm_generation
            || atomic_load_explicit(
                &token.arbiter->generation, memory_order_acquire)
                != token.selection_generation
            || token.arm >= atomic_load_explicit(&token.arbiter->arm_count, memory_order_acquire)
            || atomic_load_explicit(
                &token.arbiter->arms[token.arm].generation,
                memory_order_acquire) != token.arm_generation
            || atomic_load_explicit(
                &token.arbiter->arms[token.arm].state,
                memory_order_acquire) != ORES_NATIVE_SELECT_ARM_REGISTERED)
        return 0;
    return 1;
}

static inline int ores_native_select_token_registration_identity(OresNativeSelectToken token) {
    if (!ores_native_select_entry_pin(token.arbiter)) return 0;
    const int result = ores_native_select_token_registration_identity_pinned(token);
    ores_native_select_entry_unpin(token.arbiter);
    return result;
}

static inline int ores_native_select_token_registered_pinned(
        OresNativeSelectToken token) {
    return ores_native_select_token_registration_identity_pinned(token)
        && atomic_load_explicit(
            &token.arbiter->winner, memory_order_acquire) == 0;
}

static inline int ores_native_select_token_registered(OresNativeSelectToken token) {
    if (!ores_native_select_entry_pin(token.arbiter)) return 0;
    const int result = ores_native_select_token_registered_pinned(token);
    ores_native_select_entry_unpin(token.arbiter);
    return result;
}

/*
 * Transfer one registered arm into a source implementation (for example the
 * scheduler-owned async-send descriptor). After this succeeds, the caller's
 * copied token is observation-only: generic try_commit()/detach() reject it.
 *
 * The source must use the BOUND-only helpers below. This prevents a coordinator
 * or stale helper from declaring a selectable send the winner before the
 * source's real irreversible commit point (mailbox-credit publication).
 */
static inline int ores_native_select_bind_source_pinned(
        OresNativeSelectToken token) {
    if (!token.arbiter || !token.selection_generation
            || !token.arm_generation
            || atomic_load_explicit(
                &token.arbiter->generation, memory_order_acquire)
                != token.selection_generation
            || token.arm >= atomic_load_explicit(&token.arbiter->arm_count, memory_order_acquire)
            || atomic_load_explicit(
                &token.arbiter->arms[token.arm].generation,
                memory_order_acquire) != token.arm_generation)
        return 0;

    unsigned expected = ORES_NATIVE_SELECT_ARM_REGISTERED;
    if (!atomic_compare_exchange_strong_explicit(
            &token.arbiter->arms[token.arm].state,
            &expected,
            ORES_NATIVE_SELECT_ARM_BOUND,
            memory_order_acq_rel,
            memory_order_acquire))
        return 0;

    /* A winner/seal can race the handoff. If it did, retire this token here so
     * the source never publishes work for a selection it no longer owns. */
    if (atomic_load_explicit(
            &token.arbiter->winner, memory_order_acquire) != 0
            || atomic_load_explicit(
                &token.arbiter->generation, memory_order_acquire)
                != token.selection_generation) {
        unsigned bound = ORES_NATIVE_SELECT_ARM_BOUND;
        if (atomic_compare_exchange_strong_explicit(
                &token.arbiter->arms[token.arm].state,
                &bound,
                ORES_NATIVE_SELECT_ARM_DETACHED,
                memory_order_acq_rel,
                memory_order_acquire))
            ores_native_select_retire_token_pinned(token.arbiter);
        return 0;
    }
    return 1;
}

static inline int ores_native_select_bind_source(OresNativeSelectToken token) {
    if (!ores_native_select_entry_pin(token.arbiter)) return 0;
    const int result = ores_native_select_bind_source_pinned(token);
    ores_native_select_entry_unpin(token.arbiter);
    return result;
}

static inline int ores_native_select_token_bound_pinned(
        OresNativeSelectToken token) {
    if (!token.arbiter || !token.selection_generation
            || !token.arm_generation
            || atomic_load_explicit(
                &token.arbiter->generation, memory_order_acquire)
                != token.selection_generation
            || token.arm >= atomic_load_explicit(&token.arbiter->arm_count, memory_order_acquire)
            || atomic_load_explicit(
                &token.arbiter->arms[token.arm].generation,
                memory_order_acquire) != token.arm_generation
            || atomic_load_explicit(
                &token.arbiter->arms[token.arm].state,
                memory_order_acquire) != ORES_NATIVE_SELECT_ARM_BOUND)
        return 0;
    return atomic_load_explicit(
        &token.arbiter->winner, memory_order_acquire) == 0;
}

static inline int ores_native_select_token_bound(OresNativeSelectToken token) {
    if (!ores_native_select_entry_pin(token.arbiter)) return 0;
    const int result = ores_native_select_token_bound_pinned(token);
    ores_native_select_entry_unpin(token.arbiter);
    return result;
}

static inline OresNativeSelectCommitResult
ores_native_select_try_commit_bound_pinned(OresNativeSelectToken token) {
    if (!token.arbiter || !token.selection_generation
            || !token.arm_generation
            || atomic_load_explicit(
                &token.arbiter->generation, memory_order_acquire)
                != token.selection_generation
            || token.arm >= atomic_load_explicit(&token.arbiter->arm_count, memory_order_acquire)
            || atomic_load_explicit(
                &token.arbiter->arms[token.arm].generation,
                memory_order_acquire) != token.arm_generation)
        return ORES_NATIVE_SELECT_INVALID;

    unsigned expected = ORES_NATIVE_SELECT_ARM_BOUND;
    if (!atomic_compare_exchange_strong_explicit(
            &token.arbiter->arms[token.arm].state,
            &expected,
            ORES_NATIVE_SELECT_ARM_COMMITTING,
            memory_order_acq_rel,
            memory_order_acquire))
        return ORES_NATIVE_SELECT_INVALID;

    uint_fast64_t winner = 0;
    const uint_fast64_t encoded = token.arm + UINT64_C(1);
    if (atomic_compare_exchange_strong_explicit(
            &token.arbiter->winner,
            &winner,
            encoded,
            memory_order_acq_rel,
            memory_order_acquire)) {
        atomic_store_explicit(
            &token.arbiter->arms[token.arm].state,
            ORES_NATIVE_SELECT_ARM_COMMITTED,
            memory_order_release);
        ores_native_select_retire_token_pinned(token.arbiter);
        return ORES_NATIVE_SELECT_WON;
    }

    atomic_store_explicit(
        &token.arbiter->arms[token.arm].state,
        ORES_NATIVE_SELECT_ARM_DETACHED,
        memory_order_release);
    ores_native_select_retire_token_pinned(token.arbiter);
    return winner == ORES_NATIVE_SELECT_WINNER_SEALED
            || winner == ORES_NATIVE_SELECT_WINNER_REARMING
        ? ORES_NATIVE_SELECT_SEALED
        : ORES_NATIVE_SELECT_LOST;
}

static inline OresNativeSelectCommitResult ores_native_select_try_commit_bound(OresNativeSelectToken token) {
    if (!ores_native_select_entry_pin(token.arbiter)) return ORES_NATIVE_SELECT_INVALID;
    const OresNativeSelectCommitResult result = ores_native_select_try_commit_bound_pinned(token);
    ores_native_select_entry_unpin(token.arbiter);
    return result;
}

static inline int ores_native_select_detach_bound_pinned(
        OresNativeSelectToken token) {
    if (!token.arbiter || !token.selection_generation
            || !token.arm_generation
            || atomic_load_explicit(
                &token.arbiter->generation, memory_order_acquire)
                != token.selection_generation
            || token.arm >= atomic_load_explicit(&token.arbiter->arm_count, memory_order_acquire)
            || atomic_load_explicit(
                &token.arbiter->arms[token.arm].generation,
                memory_order_acquire) != token.arm_generation)
        return 0;
    unsigned expected = ORES_NATIVE_SELECT_ARM_BOUND;
    if (!atomic_compare_exchange_strong_explicit(
            &token.arbiter->arms[token.arm].state,
            &expected,
            ORES_NATIVE_SELECT_ARM_DETACHED,
            memory_order_acq_rel,
            memory_order_acquire))
        return 0;
    ores_native_select_retire_token_pinned(token.arbiter);
    return 1;
}

static inline int ores_native_select_detach_bound(OresNativeSelectToken token) {
    if (!ores_native_select_entry_pin(token.arbiter)) return 0;
    const int result = ores_native_select_detach_bound_pinned(token);
    ores_native_select_entry_unpin(token.arbiter);
    return result;
}

static inline OresNativeSelectCommitResult ores_native_select_try_commit_pinned(
        OresNativeSelectToken token) {
    if (!token.arbiter || !token.selection_generation
            || !token.arm_generation
            || atomic_load_explicit(
                &token.arbiter->generation, memory_order_acquire)
                != token.selection_generation
            || token.arm >= atomic_load_explicit(&token.arbiter->arm_count, memory_order_acquire)
            || atomic_load_explicit(
                &token.arbiter->arms[token.arm].generation,
                memory_order_acquire) != token.arm_generation)
        return ORES_NATIVE_SELECT_INVALID;

    unsigned expected = ORES_NATIVE_SELECT_ARM_REGISTERED;
    if (!atomic_compare_exchange_strong_explicit(
            &token.arbiter->arms[token.arm].state,
            &expected,
            ORES_NATIVE_SELECT_ARM_COMMITTING,
            memory_order_acq_rel,
            memory_order_acquire))
        return ORES_NATIVE_SELECT_INVALID;

    uint_fast64_t winner = 0;
    const uint_fast64_t encoded = token.arm + UINT64_C(1);
    if (atomic_compare_exchange_strong_explicit(
            &token.arbiter->winner,
            &winner,
            encoded,
            memory_order_acq_rel,
            memory_order_acquire)) {
        atomic_store_explicit(
            &token.arbiter->arms[token.arm].state,
            ORES_NATIVE_SELECT_ARM_COMMITTED,
            memory_order_release);
        ores_native_select_retire_token_pinned(token.arbiter);
        return ORES_NATIVE_SELECT_WON;
    }

    atomic_store_explicit(
        &token.arbiter->arms[token.arm].state,
        ORES_NATIVE_SELECT_ARM_DETACHED,
        memory_order_release);
    ores_native_select_retire_token_pinned(token.arbiter);
    return winner == ORES_NATIVE_SELECT_WINNER_SEALED
            || winner == ORES_NATIVE_SELECT_WINNER_REARMING
        ? ORES_NATIVE_SELECT_SEALED
        : ORES_NATIVE_SELECT_LOST;
}

static inline OresNativeSelectCommitResult ores_native_select_try_commit(OresNativeSelectToken token) {
    if (!ores_native_select_entry_pin(token.arbiter)) return ORES_NATIVE_SELECT_INVALID;
    const OresNativeSelectCommitResult result = ores_native_select_try_commit_pinned(token);
    ores_native_select_entry_unpin(token.arbiter);
    return result;
}

static inline int ores_native_select_detach_pinned(OresNativeSelectToken token) {
    if (!token.arbiter || !token.selection_generation
            || !token.arm_generation
            || atomic_load_explicit(
                &token.arbiter->generation, memory_order_acquire)
                != token.selection_generation
            || token.arm >= atomic_load_explicit(&token.arbiter->arm_count, memory_order_acquire)
            || atomic_load_explicit(
                &token.arbiter->arms[token.arm].generation,
                memory_order_acquire) != token.arm_generation)
        return 0;
    unsigned expected = ORES_NATIVE_SELECT_ARM_REGISTERED;
    if (!atomic_compare_exchange_strong_explicit(
            &token.arbiter->arms[token.arm].state,
            &expected,
            ORES_NATIVE_SELECT_ARM_DETACHED,
            memory_order_acq_rel,
            memory_order_acquire))
        return 0;
    ores_native_select_retire_token_pinned(token.arbiter);
    return 1;
}

static inline int ores_native_select_detach(OresNativeSelectToken token) {
    if (!ores_native_select_entry_pin(token.arbiter)) return 0;
    const int result = ores_native_select_detach_pinned(token);
    ores_native_select_entry_unpin(token.arbiter);
    return result;
}

static inline int ores_native_select_seal_pinned(
        OresNativeSelectArbiter* arbiter,
        uint64_t generation) {
    if (!arbiter || !generation || generation == UINT64_MAX
            || atomic_load_explicit(
                &arbiter->generation, memory_order_acquire) != generation)
        return 0;

    uint_fast64_t expected = 0;
    const int sealed_before_winner = atomic_compare_exchange_strong_explicit(
        &arbiter->winner,
        &expected,
        (uint_fast64_t)ORES_NATIVE_SELECT_WINNER_SEALED,
        memory_order_acq_rel,
        memory_order_acquire);

    /*
     * If another winner was already terminal, a concurrent owner may rearm.
     * Never let a delayed seal from generation N detach registrations in N+1.
     * Active tokens fence rearm while there are actual losers to retire.
     */
    if (atomic_load_explicit(
            &arbiter->generation, memory_order_acquire) != generation)
        return 0;
    if (!sealed_before_winner
            && atomic_load_explicit(
                &arbiter->active_tokens, memory_order_acquire) == 0)
        return 0;

    const size_t arm_count = atomic_load_explicit(
        &arbiter->arm_count, memory_order_acquire);
    for (size_t i = 0; i < arm_count; ++i) {
        if (atomic_load_explicit(
                &arbiter->generation, memory_order_acquire) != generation)
            return 0;

        unsigned state = ORES_NATIVE_SELECT_ARM_REGISTERED;
        if (atomic_compare_exchange_strong_explicit(
                &arbiter->arms[i].state,
                &state,
                ORES_NATIVE_SELECT_ARM_DETACHED,
                memory_order_acq_rel,
                memory_order_acquire)) {
            ores_native_select_retire_token_pinned(arbiter);
            continue;
        }
        state = ORES_NATIVE_SELECT_ARM_BOUND;
        if (atomic_compare_exchange_strong_explicit(
                &arbiter->arms[i].state,
                &state,
                ORES_NATIVE_SELECT_ARM_DETACHED,
                memory_order_acq_rel,
                memory_order_acquire))
            ores_native_select_retire_token_pinned(arbiter);
    }
    return sealed_before_winner;
}

static inline int ores_native_select_seal(OresNativeSelectArbiter* arbiter, uint64_t generation) {
    if (!ores_native_select_entry_pin(arbiter)) return 0;
    const int result = ores_native_select_seal_pinned(arbiter, generation);
    ores_native_select_entry_unpin(arbiter);
    return result;
}

static inline int ores_native_select_winner_generation(
        const OresNativeSelectArbiter* arbiter,
        uint64_t generation,
        uint64_t* arm_out) {
    if (!arbiter || !arm_out || !generation
            || atomic_load_explicit(
                &arbiter->generation, memory_order_acquire) != generation)
        return 0;
    const uint64_t winner = atomic_load_explicit(
        &arbiter->winner, memory_order_acquire);
    if (!winner
            || winner == ORES_NATIVE_SELECT_WINNER_SEALED
            || winner == ORES_NATIVE_SELECT_WINNER_REARMING)
        return 0;
    /*
     * Recheck after winner observation. A stale completion may race terminal
     * generation rearm; it must never attribute N+1's winner to N.
     */
    if (atomic_load_explicit(
            &arbiter->generation, memory_order_acquire) != generation)
        return 0;
    *arm_out = winner - UINT64_C(1);
    return 1;
}

/* Current-generation convenience for owner-local diagnostics/tests only.
 * Async callbacks and scheduler descriptors must use the generation-fenced
 * form above with the generation carried by their capability. */
static inline int ores_native_select_winner(
        const OresNativeSelectArbiter* arbiter,
        uint64_t* arm_out) {
    if (!arbiter) return 0;
    const uint64_t generation = atomic_load_explicit(
        &arbiter->generation, memory_order_acquire);
    return ores_native_select_winner_generation(
        arbiter, generation, arm_out);
}

static inline size_t ores_native_select_active_tokens(
        const OresNativeSelectArbiter* arbiter) {
    return arbiter
        ? atomic_load_explicit(
            &arbiter->active_tokens, memory_order_acquire)
        : 0;
}
