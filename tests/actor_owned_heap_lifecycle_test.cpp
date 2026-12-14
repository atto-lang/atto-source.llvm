#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <thread>
#include <atomic>
#include <array>
#if defined(__unix__) || defined(__APPLE__)
#include <signal.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "actor heap check failed at %d\n", __LINE__); return 1; } } while (0)

enum Misuse { WRONG_OWNER, WRONG_EPOCH, FORGED_SLOT, DROP_LOANED, WRITE_LOANED, STALE_SLOT_REUSED, FOREIGN_SLOT, DOUBLE_LOAN_RELEASE, REENTER, CALL_AFTER_RETIRE, FOREIGN_CARRIER_TURN, NESTED_CARRIER_ACTOR, FORGED_EXTERNAL_LEASE, FORGED_EXTERNAL_DOMAIN, EXTERNAL_AFTER_RETIRE, TRY_WRONG_OWNER, TRY_NESTED_CARRIER };
static void invalid_call(enum Misuse which) {
#if !defined(ORES_HEAP_NO_LINK_WRAP)
/* Linker --wrap intercepts calls from production ActorOwnedI64Heap.c,
 * not its C++ test host's unrelated allocator traffic. Check actual bytes
 * BEFORE real free at O0/O2, never after the allocation lifetime ends.
 * This is scalar-heap direct linkage, NOT process-wide GC certification. */
struct TrackedHeapAllocation { void* p; size_t bytes; };
static TrackedHeapAllocation tracked_heap[32];
static size_t tracked_heap_count;
static size_t scrubbed_physical_frees;
extern "C" void* __real_calloc(size_t count, size_t size);
extern "C" void __real_free(void*);
extern "C" void* __wrap_calloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) abort();
    void* p = __real_calloc(count, size);
    if (p) {
        if (tracked_heap_count == 32) abort();
        tracked_heap[tracked_heap_count++] = TrackedHeapAllocation{p, count * size};
    }
    return p;
}
extern "C" void __wrap_free(void* p) {
    if (!p) return;
    size_t i = 0;
    while (i < tracked_heap_count && tracked_heap[i].p != p) ++i;
    if (i == tracked_heap_count) abort();
    const volatile unsigned char* bytes =
        static_cast<const volatile unsigned char*>(p);
    for (size_t j = 0; j < tracked_heap[i].bytes; ++j) {
        if (bytes[j] != 0) {
            fputs("ACTOR_OWNED_I64_HEAP_UNSCRUBBED_PRE_FREE\n", stderr);
            abort();
        }
    }
    tracked_heap[i] = tracked_heap[--tracked_heap_count];
    ++scrubbed_physical_frees;
    __real_free(p);
}
#endif /* !ORES_HEAP_NO_LINK_WRAP */

enum Misuse { WRONG_OWNER, WRONG_EPOCH, FORGED_SLOT, DROP_LOANED, WRITE_LOANED, STALE_SLOT_REUSED, FOREIGN_SLOT, DOUBLE_LOAN_RELEASE, REENTER, CALL_AFTER_RETIRE, CROSS_CARRIER_TOKEN, NESTED_DIFFERENT_HEAP };
static void invalid_call(enum Misuse which, int foreign_ready_fd) {
    OresActorSlot foreign_slot = {0, 0, 0};
    if (which == FOREIGN_SLOT) {
        /* Prepare a real, readable slot on a separate heap, then leave its
         * turn BEFORE entering the target heap. A nested-turn abort must
         * not satisfy the foreign-domain negative test. */
        OresActorI64Heap* foreign = ores_actor_i64_heap_open(30, 7, 2);
        OresActorTurn other = ores_actor_i64_heap_enter(foreign, 30, 7);
        foreign_slot = ores_actor_i64_heap_new(foreign, other, 5);
        if (ores_actor_i64_heap_read(foreign, other, foreign_slot) != 5) exit(92);
        ores_actor_i64_heap_leave(foreign, other);
    }
    OresActorI64Heap* heap = ores_actor_i64_heap_open(29, 7, 2);
    OresActorTurn turn = ores_actor_i64_heap_enter(heap, 29, 7);
    OresActorSlot slot = ores_actor_i64_heap_new(heap, turn, 99);
    if (which == WRONG_OWNER) {
        ores_actor_i64_heap_leave(heap, turn);
        (void) ores_actor_i64_heap_enter(heap, 30, 7);
    } else if (which == WRONG_EPOCH) {
        ores_actor_i64_heap_leave(heap, turn);
        OresActorTurn current = ores_actor_i64_heap_enter(heap, 29, 7);
        (void) current;
        (void) ores_actor_i64_heap_read(heap, turn, slot);
    } else if (which == FORGED_SLOT) {
        slot.domain++;
        (void) ores_actor_i64_heap_read(heap, turn, slot);
    } else if (which == DROP_LOANED) {
        (void) ores_actor_i64_heap_borrow(heap, turn, slot);
        ores_actor_i64_heap_drop(heap, turn, slot);
    } else if (which == WRITE_LOANED) {
        (void) ores_actor_i64_heap_borrow(heap, turn, slot);
        /* Even a different admitted turn must not mutate shared-borrowed data. */
        ores_actor_i64_heap_leave(heap, turn);
        OresActorTurn resumed = ores_actor_i64_heap_enter(heap, 29, 7);
        ores_actor_i64_heap_write(heap, resumed, slot, 22);
    } else if (which == STALE_SLOT_REUSED) {
        ores_actor_i64_heap_drop(heap, turn, slot);
        (void) ores_actor_i64_heap_new(heap, turn, 12);
        (void) ores_actor_i64_heap_read(heap, turn, slot);
    } else if (which == FOREIGN_SLOT) {
        /* Match numeric slot identity, differ only by heap domain. */
        if (foreign_slot.domain == slot.domain || foreign_slot.index != slot.index
            || foreign_slot.generation != slot.generation
            || ores_actor_i64_heap_read(heap, turn, slot) != 99) exit(92);
#if defined(__unix__) || defined(__APPLE__)
        const char reached = 'R';
        if (write(foreign_ready_fd, &reached, 1) != 1) exit(92);
#else
        (void)foreign_ready_fd;
#endif
        (void) ores_actor_i64_heap_read(heap, turn, foreign_slot);
    } else if (which == DOUBLE_LOAN_RELEASE) {
        OresActorLoan loan = ores_actor_i64_heap_borrow(heap, turn, slot);
        ores_actor_i64_heap_release(heap, loan);
        ores_actor_i64_heap_release(heap, loan);
    } else if (which == REENTER) {
        (void) ores_actor_i64_heap_enter(heap, 29, 7);
    } else if (which == CALL_AFTER_RETIRE) {
        ores_actor_i64_heap_retire(heap);
        (void) ores_actor_i64_heap_new(heap, turn, 6);
    } else if (which == CROSS_CARRIER_TOKEN) {
        /* Logical domain/epoch match, but this token was admitted on the
         * forked child's main carrier, not on the child native thread. */
        std::thread thief([&] {
            (void) ores_actor_i64_heap_read(heap, turn, slot);
        });
        stolen.join();
    } else if (which == NESTED_CARRIER_ACTOR) {
        OresActorI64Heap* other = ores_actor_i64_heap_open(30, 8, 1);
        (void) ores_actor_i64_heap_enter(other, 30, 8);
    } else if (which == FORGED_EXTERNAL_LEASE) {
        OresActorExternalLease lease = ores_actor_i64_heap_external_acquire(heap, turn);
        ++lease.generation;
        ores_actor_i64_heap_external_release(heap, &lease);
    } else if (which == FORGED_EXTERNAL_DOMAIN) {
        OresActorExternalLease lease = ores_actor_i64_heap_external_acquire(heap, turn);
        ++lease.domain;
        ores_actor_i64_heap_external_release(heap, &lease);
    } else if (which == EXTERNAL_AFTER_RETIRE) {
        ores_actor_i64_heap_retire(heap);
        (void) ores_actor_i64_heap_external_acquire(heap, turn);
    } else if (which == TRY_WRONG_OWNER) {
        ores_actor_i64_heap_leave(heap, turn);
        OresActorTurn attempted = {0, 0};
        (void) ores_actor_i64_heap_try_enter(heap, 30, 7, &attempted);
    } else if (which == TRY_NESTED_CARRIER) {
        OresActorTurn attempted = {0, 0};
        (void) ores_actor_i64_heap_try_enter(heap, 29, 7, &attempted);
        thief.join();
    } else if (which == NESTED_DIFFERENT_HEAP) {
        /* Two actor turns cannot execute simultaneously on one carrier,
         * even if they have different domain IDs. */
        OresActorI64Heap* sibling = ores_actor_i64_heap_open(30, 8, 2);
        (void) ores_actor_i64_heap_enter(sibling, 30, 8);
    }
    /* None of these calls may finish normally. */
}
#if defined(__unix__) || defined(__APPLE__)
static int rejects(enum Misuse which) {
    int ready_pipe[2] = {-1, -1};
    if (which == FOREIGN_SLOT && pipe(ready_pipe) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) {
        if (ready_pipe[0] >= 0) { close(ready_pipe[0]); close(ready_pipe[1]); }
        return 0;
    }
    if (pid == 0) {
        if (ready_pipe[0] >= 0) close(ready_pipe[0]);
        struct rlimit limit = {0, 0};
        (void) setrlimit(RLIMIT_CORE, &limit);
        invalid_call(which, ready_pipe[1]);
        _exit(91);
    }
    if (ready_pipe[1] >= 0) close(ready_pipe[1]);
    int status = 0;
    const bool waited = waitpid(pid, &status, 0) == pid;
    bool reached = true;
    if (ready_pipe[0] >= 0) {
        char marker = 0;
        reached = read(ready_pipe[0], &marker, 1) == 1 && marker == 'R';
        close(ready_pipe[0]);
    }
    return waited && reached && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}
#endif
typedef struct {
    OresActorI64Heap* heap;
    uint64_t expected;
    uint64_t updated;
    int failed;
} Carrier;
static int second_carrier(void* argument) {
    Carrier* carrier = (Carrier*) argument;
    OresActorTurn turn = ores_actor_i64_heap_enter(carrier->heap, 29, 7);
    OresActorSlot slot = ores_actor_i64_heap_new(carrier->heap, turn, (int64_t) carrier->expected);
    if (ores_actor_i64_heap_read(carrier->heap, turn, slot) != (int64_t) carrier->expected) carrier->failed = 1;
    ores_actor_i64_heap_write(carrier->heap, turn, slot, (int64_t) carrier->updated);
    if (ores_actor_i64_heap_read(carrier->heap, turn, slot) != (int64_t) carrier->updated) carrier->failed = 1;
    ores_actor_i64_heap_drop(carrier->heap, turn, slot);
    ores_actor_i64_heap_leave(carrier->heap, turn);
    return 0;
}

/* Adversarial scheduler admission: contenders never spin inside the heap
 * on an expected busy state; they yield and resubmit. This native serial
 * backend implements max executing turns=1, not the future opt-in >1 ABI. */
static int concurrent_nonparking_admission_stress() {
    constexpr int carriers = 4;
    constexpr int per_carrier = 128;
    constexpr int max_attempts = 100000;
    OresActorI64Heap* heap = ores_actor_i64_heap_open(990, 1, 2);
    std::atomic<int> executing{0};
    std::atomic<int> peak{0};
    std::atomic<int> completed{0};
    std::atomic<int> failures{0};
    std::array<std::thread, carriers> threads;
    for (auto& worker : threads) {
        worker = std::thread([&] {
            for (int iteration = 0; iteration < per_carrier; ++iteration) {
                OresActorTurn turn{77, 88};
                OresActorTryEnterResult result = ORES_ACTOR_TRY_LOCK_BUSY;
                bool admitted = false;
                for (int attempt = 0; attempt < max_attempts; ++attempt) {
                    result = ores_actor_i64_heap_try_enter(heap, 990, 1, &turn);
                    if (result == ORES_ACTOR_TRY_ENTERED) {
                        admitted = true;
                        break;
                    }
                    if (turn.domain != 0 || turn.epoch != 0) ++failures;
                    if (result != ORES_ACTOR_TRY_LOCK_BUSY
                            && result != ORES_ACTOR_TRY_ACTOR_ACTIVE) {
                        ++failures;
                        break;
                    }
                    std::this_thread::yield();
                }
                if (!admitted) { ++failures; return; }
                const int active = executing.fetch_add(1) + 1;
                if (active != 1) ++failures;
                int observed = peak.load();
                while (active > observed && !peak.compare_exchange_weak(observed, active)) { }
                if (turn.domain == 0 || turn.epoch == 0) ++failures;
                std::this_thread::yield();
                executing.fetch_sub(1);
                ores_actor_i64_heap_leave(heap, turn);
                ++completed;
            }
        });
    }
    for (auto& worker : threads) worker.join();
    int failed = failures.load() || peak.load() != 1
        || completed.load() != carriers * per_carrier || executing.load() != 0;
    ores_actor_i64_heap_retire(heap);
    if (!ores_actor_i64_heap_try_destroy(heap)) failed = 1;
    return failed;
static int test_long_lived_source_actor_heap_churn(void) {
    /* 100,000 transients on ONE heap rather than 100,000 short-lived
     * processes. A persistent compiler-declared field must survive all
     * reuses. Each temporary allocation is explicitly dropped. */
    const uint64_t owner = 3301u, incarnation = 11u;
    OresActorI64Heap* heap = ores_actor_i64_heap_open(owner, incarnation, 2u);
    CHECK(heap != nullptr);
    OresActorTurn initial = ores_actor_i64_heap_enter(heap, owner, incarnation);
    ores_actor_i64_heap_field_init_mutable(
        heap, initial.domain, initial.epoch, 0u, 41);
    ores_actor_i64_heap_leave(heap, initial);
    uint64_t last_generation = 0;
    for (int turn_index = 0; turn_index < 1000; ++turn_index) {
        OresActorTurn turn = ores_actor_i64_heap_enter(heap, owner, incarnation);
        CHECK(ores_actor_i64_heap_field_read(
                  heap, turn.domain, turn.epoch, 0u) == 41 + turn_index);
        for (int j = 0; j < 100; ++j) {
            const int64_t value = (int64_t)turn_index * 100 + j;
            OresActorSlot temporary = ores_actor_i64_heap_new(heap, turn, value);
            CHECK(temporary.domain == turn.domain && temporary.index == 1u);
            CHECK(temporary.generation > last_generation);
            last_generation = temporary.generation;
            CHECK(ores_actor_i64_heap_read(heap, turn, temporary) == value);
            ores_actor_i64_heap_write(heap, turn, temporary, value + 1);
            CHECK(ores_actor_i64_heap_read(heap, turn, temporary) == value + 1);
            ores_actor_i64_heap_drop(heap, turn, temporary);
        }
        ores_actor_i64_heap_field_write(
            heap, turn.domain, turn.epoch, 0u, 42 + turn_index);
        ores_actor_i64_heap_leave(heap, turn);
    }
    OresActorTurn final_turn = ores_actor_i64_heap_enter(heap, owner, incarnation);
    CHECK(ores_actor_i64_heap_field_read(
              heap, final_turn.domain, final_turn.epoch, 0u) == 1041);
    /* Simulate a suspended read borrow. Its lease outlives the native
     * turn and can be released from a different trusted host carrier. */
    OresActorSlot field = {final_turn.domain, 0u, 1u};
    OresActorLoan suspended = ores_actor_i64_heap_borrow(heap, final_turn, field);
    /* Supervisor cancellation may retire a heap while its final actor turn
     * is still unwinding. Neither an active turn nor its cross-turn loan
     * permits physical release. A retired turn may still leave. */
    ores_actor_i64_heap_retire(heap);
    CHECK(ores_actor_i64_heap_try_destroy(heap) == 0);
    ores_actor_i64_heap_leave(heap, final_turn);
    CHECK(ores_actor_i64_heap_try_destroy(heap) == 0);
    std::thread releaser([&] { ores_actor_i64_heap_release(heap, suspended); });
    releaser.join();
    CHECK(ores_actor_i64_heap_try_destroy(heap) == 1);
    return 0;
}

int main(void) {
    CHECK(concurrent_nonparking_admission_stress() == 0);
    /* One actor heap survives between logical turns and native carriers. */
    OresActorI64Heap* heap = ores_actor_i64_heap_open(29, 7, 2);
    OresActorTurn first = ores_actor_i64_heap_enter(heap, 29, 7);
    OresActorSlot saved = ores_actor_i64_heap_new(heap, first, 40);
    CHECK(ores_actor_i64_heap_read(heap, first, saved) == 40);
    // A second carrier must not park or receive a token while this actor is
    // physically executing. A denial MUST clear a reused output token.
    int was_busy = -1;
    OresActorTurn denied = {123, 456};
    std::thread overlapping([&] {
        was_busy = ores_actor_i64_heap_try_enter(heap, 29, 7, &denied);
    });
    overlapping.join();
    CHECK(was_busy == 0 && denied.domain == 0 && denied.epoch == 0);
    OresActorLoan suspended = ores_actor_i64_heap_borrow(heap, first, saved);
    /* A live actor cannot take a second physical turn, even on its
     * current native carrier. Busy admission leaves its output untouched. */
    OresActorTurn denied = {0, 0};
    CHECK(ores_actor_i64_heap_try_enter(heap, 29, 7, &denied)
          == ORES_ACTOR_TRY_CARRIER_OCCUPIED);
    CHECK(denied.domain == 0 && denied.epoch == 0);
    ores_actor_i64_heap_leave(heap, first); /* simulates await/suspension */
    OresActorTurn next = {0, 0};
    CHECK(ores_actor_i64_heap_try_enter(heap, 29, 7, &next)
          == ORES_ACTOR_TRY_ENTERED);
    CHECK(ores_actor_i64_heap_try_enter(heap, 29, 7, &denied) == 0);
    CHECK(denied.domain == 0 && denied.epoch == 0);
    bool competitor_denied = false;
    std::thread competitor([&] {
        OresActorTurn busy = {91, 92};
        competitor_denied = ores_actor_i64_heap_try_enter(heap, 29, 7, &busy) == 0
            && busy.domain == 91 && busy.epoch == 92;
    });
    competitor.join();
    CHECK(competitor_denied);
    ores_actor_i64_heap_leave(heap, first); /* simulates await/suspension */
    OresActorTurn next = {0, 0};
    CHECK(ores_actor_i64_heap_try_enter(heap, 29, 7, &next) == 1);
    CHECK(next.domain == first.domain && next.epoch > first.epoch);
    CHECK(ores_actor_i64_heap_read(heap, next, saved) == 40);
    ores_actor_i64_heap_leave(heap, next); /* shared loan still protects saved */
    /* A different native thread executes the next actor turn. */
    Carrier carrier = {heap, 21, 43, 0};
    int exit_status = -1;
    std::thread native([&] { exit_status = second_carrier(&carrier); });
    native.join();
    CHECK(exit_status == 0 && !carrier.failed);
    OresActorTurn after = ores_actor_i64_heap_enter(heap, 29, 7);
    CHECK(ores_actor_i64_heap_read(heap, after, saved) == 40);
    ores_actor_i64_heap_leave(heap, after);
    /* End the read-only lease before admitting an exclusive write. */
    ores_actor_i64_heap_release(heap, suspended);
    OresActorTurn writable = ores_actor_i64_heap_enter(heap, 29, 7);
    ores_actor_i64_heap_write(heap, writable, saved, 42);
    CHECK(ores_actor_i64_heap_read(heap, writable, saved) == 42);
    OresActorLoan shutdown_hold = ores_actor_i64_heap_borrow(heap, writable, saved);
    ores_actor_i64_heap_leave(heap, writable);
    ores_actor_i64_heap_retire(heap);
    CHECK(ores_actor_i64_heap_try_destroy(heap) == 0); /* outstanding loan */
    ores_actor_i64_heap_release(heap, shutdown_hold);
    CHECK(ores_actor_i64_heap_try_destroy(heap) == 1);

    /* Lifetime-only external owners block physical free without carrying any
     * slot/read authority. Release may happen on a callback carrier. */
    OresActorI64Heap* external_heap = ores_actor_i64_heap_open(41, 2, 2);
    OresActorTurn external_turn = ores_actor_i64_heap_enter(external_heap, 41, 2);
    (void) ores_actor_i64_heap_new(external_heap, external_turn, 123);
    OresActorExternalLease external =
        ores_actor_i64_heap_external_acquire(external_heap, external_turn);
    ores_actor_i64_heap_leave(external_heap, external_turn);
    ores_actor_i64_heap_retire(external_heap);
    CHECK(ores_actor_i64_heap_try_destroy(external_heap) == 0);
    std::thread callback_release([&] {
        ores_actor_i64_heap_external_release(external_heap, &external);
        ores_actor_i64_heap_external_release(external_heap, &external);
    });
    callback_release.join();
    CHECK(external.domain == 0 && external.index == 0 && external.generation == 0);
    CHECK(ores_actor_i64_heap_try_destroy(external_heap) == 1);
    external_heap = nullptr;
    /* The consumed token can be retried after CONTROL has destroyed/cleared
     * the heap pointer: release must return before touching heap storage. */
    ores_actor_i64_heap_external_release(external_heap, &external);

    /* Reusing a bounded lease slot must not let an old cleanup token release
     * the newer generation occupying that slot. */
    OresActorI64Heap* reused_heap = ores_actor_i64_heap_open(42, 3, 1);
    OresActorTurn reused_turn = ores_actor_i64_heap_enter(reused_heap, 42, 3);
    OresActorExternalLease old_lease =
        ores_actor_i64_heap_external_acquire(reused_heap, reused_turn);
    OresActorExternalLease stale_copy = old_lease;
    ores_actor_i64_heap_external_release(reused_heap, &old_lease);
    CHECK(old_lease.domain == 0 && old_lease.index == 0 && old_lease.generation == 0);
    OresActorExternalLease current_lease =
        ores_actor_i64_heap_external_acquire(reused_heap, reused_turn);
    CHECK(current_lease.index == stale_copy.index);
    CHECK(current_lease.generation > stale_copy.generation);
    ores_actor_i64_heap_external_release(reused_heap, &stale_copy);
    CHECK(stale_copy.domain == 0 && stale_copy.index == 0 && stale_copy.generation == 0);
    ores_actor_i64_heap_leave(reused_heap, reused_turn);
    ores_actor_i64_heap_retire(reused_heap);
    OresActorTurn retired_denied = {0, 0};
    CHECK(ores_actor_i64_heap_try_enter(reused_heap, 42, 3, &retired_denied)
          == ORES_ACTOR_TRY_RETIRED);
    CHECK(retired_denied.domain == 0 && retired_denied.epoch == 0);
    CHECK(ores_actor_i64_heap_try_destroy(reused_heap) == 0);
    ores_actor_i64_heap_external_release(reused_heap, &current_lease);
    CHECK(current_lease.domain == 0 && current_lease.index == 0
          && current_lease.generation == 0);
    CHECK(ores_actor_i64_heap_try_destroy(reused_heap) == 1);
#if defined(__unix__) || defined(__APPLE__)
    CHECK(rejects(WRONG_OWNER));
    CHECK(rejects(WRONG_EPOCH));
    CHECK(rejects(FORGED_SLOT));
    CHECK(rejects(DROP_LOANED));
    CHECK(rejects(WRITE_LOANED));
    CHECK(rejects(STALE_SLOT_REUSED));
    CHECK(rejects(FOREIGN_SLOT));
    CHECK(rejects(DOUBLE_LOAN_RELEASE));
    CHECK(rejects(REENTER));
    CHECK(rejects(CALL_AFTER_RETIRE));
    CHECK(rejects(FOREIGN_CARRIER_TURN));
    CHECK(rejects(NESTED_CARRIER_ACTOR));
    CHECK(rejects(FORGED_EXTERNAL_LEASE));
    CHECK(rejects(FORGED_EXTERNAL_DOMAIN));
    CHECK(rejects(EXTERNAL_AFTER_RETIRE));
    CHECK(rejects(TRY_WRONG_OWNER));
    CHECK(rejects(TRY_NESTED_CARRIER));
    CHECK(rejects(CROSS_CARRIER_TOKEN));
    CHECK(rejects(NESTED_DIFFERENT_HEAP));
    CHECK(test_long_lived_source_actor_heap_churn() == 0);
#if !defined(ORES_HEAP_NO_LINK_WRAP) /* Apple ld has no --wrap: no pre-free scrub evidence there */
    CHECK(tracked_heap_count == 0);
    CHECK(scrubbed_physical_frees == 2);
#endif
    puts("SOURCE_ACTOR_HEAP_HOST_LIFECYCLE_OK|churn=100000|churn_turns=1000|negative=12|scrubbed_heap_frees=2|atto_guest=NO");
#endif
    return 0;
}
