#include "oreslang/runtime/MultiActorCarrier.hpp"
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include <memory_resource>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <stdexcept>
#include <thread>

using namespace oreslang::runtime;
using namespace std::chrono_literals;

extern "C" {
void oreslang_rt_slow_frame_init(void*);
int oreslang_rt_slow_frame_step(void*, std::uint64_t);
void oreslang_rt_slow_frame_cancel(void*);
std::int64_t oreslang_rt_slow_frame_result(void*);
void oreslang_rt_fast_frame_init(void*);
int oreslang_rt_fast_frame_step(void*, std::uint64_t);
void oreslang_rt_fast_frame_cancel(void*);
std::int64_t oreslang_rt_fast_frame_result(void*);
}

#define REQUIRE(x) do { if (!(x)) { \
    std::fprintf(stderr, "MultiActorCarrier check failed at %s:%d: %s\n", \
                 __FILE__, __LINE__, #x); std::abort(); \
} } while (0)

struct Frame { std::uint64_t state = 0, count = 0, magic = 0; };
static_assert(sizeof(Frame) == 24, "generated frame C ABI size changed");
struct SharedEvidence {
    std::atomic<int> progress_b_while_a_incomplete{0};
    std::atomic<int> errors{0};
    std::atomic<std::uint64_t> thread_tag{0};
    std::atomic<std::uint64_t> a_dispatches{0};
    std::atomic<std::uint64_t> b_completed{0};
};
struct ActorState {
    Frame frame{};
    SharedEvidence* evidence = nullptr;
    bool slow = false;
    std::uint64_t next_message = 1; // worker-only ownership
    std::atomic<std::uint64_t> completed{0};
    std::atomic<std::uint64_t> cancellations{0};
    std::atomic<std::uint64_t> last_counter{0};
    std::atomic<std::uint64_t> worker_tag{0};
};
static MultiActorCarrier::Outcome dispatch(
    void* raw, MultiActorCarrier::Message message,
    MultiActorCarrier::Cause cause, std::uint64_t fuel) noexcept {
    auto& actor = *static_cast<ActorState*>(raw);
    auto& e = *actor.evidence;
    const auto tag = static_cast<std::uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
    std::uint64_t unset = 0;
    (void)e.thread_tag.compare_exchange_strong(unset, tag);
    unset = 0;
    (void)actor.worker_tag.compare_exchange_strong(unset, tag);
    if (e.thread_tag.load() != tag || actor.worker_tag.load() != tag ||
            fuel != 32 || message.sequence != actor.next_message)
        e.errors.fetch_add(1);

    if (cause == MultiActorCarrier::Cause::initial) {
        if (actor.frame.state != 0) e.errors.fetch_add(1);
        if (actor.slow) oreslang_rt_slow_frame_init(&actor.frame);
        else oreslang_rt_fast_frame_init(&actor.frame);
    } else if (cause != MultiActorCarrier::Cause::cpu_resume ||
               actor.frame.state != 1) {
        e.errors.fetch_add(1);
    }
    if (actor.slow) e.a_dispatches.fetch_add(1);
    else if (e.a_dispatches.load() > 0 &&
             actor.evidence->b_completed.load() == 0 &&
             actor.frame.state == 1 &&
             actor.next_message == 1)
        e.progress_b_while_a_incomplete.fetch_add(1);

    const auto before = actor.frame.count;
    const int status = actor.slow
        ? oreslang_rt_slow_frame_step(&actor.frame, fuel)
        : oreslang_rt_fast_frame_step(&actor.frame, fuel);
    const auto expected = actor.slow ? 1000000000ULL : 1000ULL;
    if (actor.frame.count < before || actor.frame.count > before + fuel ||
            actor.frame.count > expected)
        e.errors.fetch_add(1);
    actor.last_counter.store(actor.frame.count);
    if (status == 1 && actor.frame.state == 1)
        return MultiActorCarrier::Outcome::cooperate;
    if (status == 0 && actor.frame.state == 2) {
        const auto result = actor.slow
            ? oreslang_rt_slow_frame_result(&actor.frame)
            : oreslang_rt_fast_frame_result(&actor.frame);
        if (result != static_cast<std::int64_t>(expected)) e.errors.fetch_add(1);
        ++actor.next_message;
        actor.completed.fetch_add(1);
        if (!actor.slow) {
            e.b_completed.fetch_add(1);
            // Reinitialization is allowed only after a complete turn.
            actor.frame = Frame{};
        }
        return MultiActorCarrier::Outcome::complete;
    }
    e.errors.fetch_add(1);
    return MultiActorCarrier::Outcome::complete;
}
static void cancel(void* raw, MultiActorCarrier::Message,
                   bool had_active) noexcept {
    auto& actor = *static_cast<ActorState*>(raw);
    const auto tag = static_cast<std::uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
    if (tag != actor.evidence->thread_tag.load())
        actor.evidence->errors.fetch_add(1);
    if (had_active) {
        if (actor.frame.state != 1) actor.evidence->errors.fetch_add(1);
        if (actor.slow) oreslang_rt_slow_frame_cancel(&actor.frame);
        else oreslang_rt_fast_frame_cancel(&actor.frame);
        actor.cancellations.fetch_add(1);
    }
}
template<class Pred>
static bool until(Pred pred, std::chrono::milliseconds duration) {
    const auto end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return pred();
}
static void test_bounded_fairness_cancellation_and_lifetime() {
    SharedEvidence evidence;
    ActorState a; a.evidence = &evidence; a.slow = true;
    ActorState b; b.evidence = &evidence;
    MultiActorCarrier::Producer expired;
    {
        MultiActorCarrier carrier(32);
        const auto aId = carrier.register_actor(&a, dispatch, cancel);
        const auto bId = carrier.register_actor(&b, dispatch, cancel);
        bool duplicate_root = false;
        try { (void)carrier.register_actor(&b, dispatch, cancel); }
        catch (const std::invalid_argument&) { duplicate_root = true; }
        REQUIRE(duplicate_root);
        ActorState unused[6];
        for (auto& st : unused) {
            st.evidence = &evidence;
            (void)carrier.register_actor(&st, dispatch, cancel);
        }
        bool overflow = false;
        try { (void)carrier.register_actor(&b, dispatch, cancel); }
        catch (const std::overflow_error&) { overflow = true; }
        REQUIRE(overflow);
        expired = carrier.producer();
        REQUIRE(!expired.try_send(aId, {1, 0})); // admission before start
        carrier.start();
        REQUIRE(!expired.try_send({aId.slot, aId.generation + 100}, {1, 0}));
        REQUIRE(!expired.try_send({0, aId.generation}, {1, 0}));
        REQUIRE(expired.try_send(aId, {1, 0}));
        REQUIRE(until([&] { return evidence.a_dispatches.load() > 0; }, 2s));
        for (std::uint64_t i = 1; i <= 64; ++i)
            REQUIRE(until([&] {
                return expired.try_send(bId, {i, static_cast<std::int64_t>(i)});
            }, 2s));
        REQUIRE(until([&] { return b.completed.load() == 64; }, 10s));
        REQUIRE(evidence.progress_b_while_a_incomplete.load() > 0);
        REQUIRE(a.completed.load() == 0);
        REQUIRE(a.last_counter.load() > 0);
        REQUIRE(evidence.errors.load() == 0);
        REQUIRE(expired.request_cancel(aId));
        REQUIRE(!expired.request_cancel(aId));
        REQUIRE(!expired.try_send(aId, {2, 0}));
        REQUIRE(until([&] { return carrier.actor_stats(aId).retired; }, 2s));
        REQUIRE(a.cancellations.load() == 1);
        REQUIRE(a.completed.load() == 0);
        REQUIRE(!expired.try_send(aId, {2, 0}));
        const auto pre = carrier.stats();
        REQUIRE(pre.accepted == 65 && pre.completed == 64);
        REQUIRE(pre.cancelled_active == 1);
        REQUIRE(pre.cooperations > 100);
        REQUIRE(pre.worker_thread_tag != 0);
        REQUIRE(pre.worker_thread_tag == a.worker_tag.load());
        REQUIRE(pre.worker_thread_tag == b.worker_tag.load());
        REQUIRE(carrier.actor_stats(bId).completed == 64);
        REQUIRE(carrier.actor_stats(bId).cooperations >= 64);
        carrier.join();
        const auto s = carrier.stats();
        REQUIRE(s.abandoned == 1);
        REQUIRE(s.protocol_failures == 0);
        REQUIRE(carrier.stopped());
        REQUIRE(a.frame.state == 3);
        REQUIRE(b.frame.state == 0); // terminal frame was reset after completion
        REQUIRE(evidence.errors.load() == 0);
        REQUIRE(!expired.try_send(bId, {65, 0}));
    }
    // Weak producer does not dereference freed carrier or state.
    REQUIRE(!expired.try_send({1, 1}, {999, 0}));
    REQUIRE(!expired.request_cancel({1, 1}));
}
struct BusyHost {
    std::atomic<int> initials{0}, resumes{0}, cancels{0}, thread_errors{0};
    std::atomic<std::uint64_t> tag{0};
};
static MultiActorCarrier::Outcome always_cooperate(
        void* ptr, MultiActorCarrier::Message,
        MultiActorCarrier::Cause cause, std::uint64_t fuel) noexcept {
    auto& s = *static_cast<BusyHost*>(ptr);
    const auto tag = static_cast<std::uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
    std::uint64_t unset = 0;
    (void)s.tag.compare_exchange_strong(unset, tag);
    if (s.tag.load() != tag || fuel != 32) s.thread_errors.fetch_add(1);
    if (cause == MultiActorCarrier::Cause::initial)
        s.initials.fetch_add(1);
    else if (cause == MultiActorCarrier::Cause::cpu_resume)
        s.resumes.fetch_add(1);
    else s.thread_errors.fetch_add(1);
    return MultiActorCarrier::Outcome::cooperate;
}
static void busy_cancel(void* ptr, MultiActorCarrier::Message,
                        bool had_active) noexcept {
    auto& s = *static_cast<BusyHost*>(ptr);
    const auto tag = static_cast<std::uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
    if (tag != s.tag.load() || !had_active)
        s.thread_errors.fetch_add(1);
    s.cancels.fetch_add(1);
}
static void test_saturation_and_concurrent_cancel() {
    BusyHost busy;
    MultiActorCarrier carrier(32);
    const auto ticket = carrier.register_actor(&busy, always_cooperate, busy_cancel);
    auto producer = carrier.producer();
    carrier.start();
    REQUIRE(producer.try_send(ticket, {1, 0}));
    REQUIRE(until([&] { return busy.initials.load() == 1; }, 2s));
    // Until the active turn completes, NONE of these 64 later messages may
    // reenter the actor. A saturated mailbox cannot block cancellation.
    for (std::uint64_t n = 2; n <= 65; ++n)
        REQUIRE(producer.try_send(ticket, {n, 0}));
    REQUIRE(!producer.try_send(ticket, {66, 0}));
    REQUIRE(busy.initials.load() == 1);
    REQUIRE(until([&] { return busy.resumes.load() >= 32; }, 2s));

    // Multiple producers racing with cancellation may only publish through
    // the bounded mutex gate; successful admissions remain accounted once.
    std::atomic<bool> release{false};
    std::atomic<int> successes{0};
    std::thread producers[4];
    for (auto& thread : producers) {
        thread = std::thread([&] {
            while (!release.load()) std::this_thread::yield();
            for (int i = 0; i != 100; ++i)
                if (producer.try_send(ticket, {1000 + static_cast<std::uint64_t>(i), 0}))
                    successes.fetch_add(1);
        });
    }
    release.store(true);
    REQUIRE(producer.request_cancel(ticket));
    for (auto& thread : producers) thread.join();
    REQUIRE(!producer.try_send(ticket, {999, 0}));
    REQUIRE(until([&] { return carrier.actor_stats(ticket).retired; }, 2s));
    REQUIRE(busy.cancels.load() == 1);
    REQUIRE(busy.thread_errors.load() == 0);
    REQUIRE(busy.initials.load() == 1);
    REQUIRE(successes.load() == 0);
    carrier.join();
    const auto stats = carrier.stats();
    REQUIRE(stats.accepted == 65);
    REQUIRE(stats.completed == 0 && stats.abandoned == 65);
    REQUIRE(stats.cancelled_active == 1 && stats.protocol_failures == 0);
    REQUIRE(stats.worker_thread_tag == busy.tag.load());
}
struct InvalidOutcomeEvidence {
    std::atomic<int> entered{0};
    std::atomic<int> canceled{0};
    std::atomic<int> wrong_cause{0};
};
static MultiActorCarrier::Outcome invalid_slice(
        void* raw, MultiActorCarrier::Message,
        MultiActorCarrier::Cause cause, std::uint64_t) noexcept {
    auto& evidence = *static_cast<InvalidOutcomeEvidence*>(raw);
    if (cause != MultiActorCarrier::Cause::initial)
        evidence.wrong_cause.fetch_add(1);
    evidence.entered.fetch_add(1);
    return static_cast<MultiActorCarrier::Outcome>(255);
}
static void invalid_cancel(void* raw, MultiActorCarrier::Message,
                           bool had_active) noexcept {
    auto& evidence = *static_cast<InvalidOutcomeEvidence*>(raw);
    if (!had_active) evidence.wrong_cause.fetch_add(1);
    evidence.canceled.fetch_add(1);
}
static void test_invalid_outcome_fails_closed() {
    InvalidOutcomeEvidence evidence;
    MultiActorCarrier carrier;
    const auto token = carrier.register_actor(&evidence, invalid_slice, invalid_cancel);
    auto producer = carrier.producer();
    carrier.start();
    REQUIRE(producer.try_send(token, {1, 7}));
    REQUIRE(until([&] { return carrier.actor_stats(token).retired; }, 2s));
    REQUIRE(evidence.entered.load() == 1);
    REQUIRE(evidence.canceled.load() == 1);
    REQUIRE(evidence.wrong_cause.load() == 0);
    REQUIRE(!producer.try_send(token, {2, 7}));
    carrier.join();
    const auto stats = carrier.stats();
    REQUIRE(stats.accepted == 1 && stats.completed == 0);
    REQUIRE(stats.abandoned == 1 && stats.protocol_failures == 1);
    REQUIRE(stats.cancelled_active == 1 && stats.cooperations == 0);
}
struct CommitRace {
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    std::atomic<int> cancel_calls{0};
    std::atomic<int> wrong_cleanup{0};
    std::atomic<std::uint64_t> worker_tag{0};
};
static MultiActorCarrier::Outcome finish_during_cancel(
        void* raw, MultiActorCarrier::Message msg,
        MultiActorCarrier::Cause cause, std::uint64_t) noexcept {
    auto& state = *static_cast<CommitRace*>(raw);
    if (cause != MultiActorCarrier::Cause::initial || msg.sequence != 1)
        state.wrong_cleanup.fetch_add(1);
    state.worker_tag.store(static_cast<std::uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id())));
    state.entered.store(true, std::memory_order_release);
    // Hold precisely one already-running guest callback until CONTROL is
    // admitted by the producer. This tests the return/commit linearization.
    while (!state.release.load(std::memory_order_acquire))
        std::this_thread::yield();
    return MultiActorCarrier::Outcome::complete;
}
static void after_completed_cancel(void* raw, MultiActorCarrier::Message,
                                   bool had_active) noexcept {
    auto& state = *static_cast<CommitRace*>(raw);
    const auto tid = static_cast<std::uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
    if (had_active || tid != state.worker_tag.load(std::memory_order_acquire))
        state.wrong_cleanup.fetch_add(1);
    state.cancel_calls.fetch_add(1);
}
static void test_complete_beats_racing_control(bool stop_carrier) {
    CommitRace state;
    MultiActorCarrier carrier;
    const auto token = carrier.register_actor(
        &state, finish_during_cancel, after_completed_cancel);
    auto sender = carrier.producer();
    carrier.start();
    REQUIRE(sender.try_send(token, {1, 0}));
    REQUIRE(until([&] { return state.entered.load(std::memory_order_acquire); }, 2s));
    // Later accepted mail is abandoned on cancellation, but the already
    // finishing slice must commit its logical completion exactly once.
    REQUIRE(sender.try_send(token, {2, 0}));
    if (stop_carrier) carrier.request_stop();
    else REQUIRE(sender.request_cancel(token));
    state.release.store(true, std::memory_order_release);
    REQUIRE(until([&] { return carrier.actor_stats(token).retired; }, 2s));
    REQUIRE(state.cancel_calls.load() == 1);
    REQUIRE(state.wrong_cleanup.load() == 0);
    REQUIRE(carrier.actor_stats(token).completed == 1);
    REQUIRE(!sender.try_send(token, {3, 0}));
    carrier.join();
    const auto stats = carrier.stats();
    REQUIRE(stats.accepted == 2);
    REQUIRE(stats.completed == 1);
    REQUIRE(stats.abandoned == 1);
    REQUIRE(stats.cancelled_active == 0);
    REQUIRE(stats.cooperations == 0);
    REQUIRE(stats.dispatches == 1);
    REQUIRE(stats.protocol_failures == 0);
    REQUIRE(stats.worker_thread_tag == state.worker_tag.load());
}
struct ReplayEvidence {
    std::atomic<int> completions{0};
    std::atomic<int> cleanup{0};
    std::atomic<int> wrong_cleanup{0};
};
static MultiActorCarrier::Outcome replay_slice(
        void* raw, MultiActorCarrier::Message message,
        MultiActorCarrier::Cause cause, std::uint64_t) noexcept {
    auto& e = *static_cast<ReplayEvidence*>(raw);
    if (message.sequence != 1 || cause != MultiActorCarrier::Cause::initial)
        e.wrong_cleanup.fetch_add(1);
    e.completions.fetch_add(1);
    return MultiActorCarrier::Outcome::complete;
}
static void replay_cancel(void* raw, MultiActorCarrier::Message,
                          bool had_active) noexcept {
    auto& e = *static_cast<ReplayEvidence*>(raw);
    if (had_active) e.wrong_cleanup.fetch_add(1);
    e.cleanup.fetch_add(1);
}
static void test_tokens_cannot_cross_carrier_lifetimes() {
    ReplayEvidence one, two;
    MultiActorCarrier::ActorToken stale;
    {
        MultiActorCarrier first;
        stale = first.register_actor(&one, replay_slice, replay_cancel);
        first.start();
        auto writer = first.producer();
        REQUIRE(writer.try_send(stale, {1, 11}));
        REQUIRE(until([&] { return first.actor_stats(stale).completed == 1; }, 2s));
        first.join();
        REQUIRE(one.completions.load() == 1);
    }
    MultiActorCarrier second;
    const auto fresh = second.register_actor(&two, replay_slice, replay_cancel);
    REQUIRE(fresh.slot == stale.slot); // same slot but different authority
    REQUIRE(fresh.generation != stale.generation);
    second.start();
    auto writer = second.producer();
    REQUIRE(!writer.try_send(stale, {1, 11}));
    REQUIRE(!writer.request_cancel(stale));
    REQUIRE(writer.try_send(fresh, {1, 11}));
    REQUIRE(until([&] { return second.actor_stats(fresh).completed == 1; }, 2s));
    second.join();
    REQUIRE(two.completions.load() == 1);
    REQUIRE(one.completions.load() == 1);
    REQUIRE(two.wrong_cleanup.load() == 0);
    REQUIRE(second.stats().accepted == 1 && second.stats().completed == 1);
    REQUIRE(second.stats().protocol_failures == 0);
}
static void test_bad_fuel_and_start_constraints() {
    for (std::uint64_t n : {0ULL, 513ULL}) {
        bool invalid = false;
        try { MultiActorCarrier carrier(n); }
        catch (const std::invalid_argument&) { invalid = true; }
        REQUIRE(invalid);
    }
    MultiActorCarrier carrier;
    bool invalid = false;
    try { (void)carrier.register_actor(nullptr, dispatch, cancel); }
    catch (const std::invalid_argument&) { invalid = true; }
    REQUIRE(invalid);
    carrier.start();
    invalid = false;
    SharedEvidence e;
    ActorState state; state.evidence = &e;
    try { (void)carrier.register_actor(&state, dispatch, cancel); }
    catch (const std::logic_error&) { invalid = true; }
    REQUIRE(invalid);
    carrier.join();
}

namespace {
// Host-side orchestration of a genuinely compiler-emitted scalar frame.
// This does not claim guest heap lowering or asynchronous I/O support.
using RetirementFence = NativeSelectContinuationFence<2>;
class RetirementMetadata final : public std::pmr::memory_resource {
    alignas(std::max_align_t) std::array<std::byte, 4096> bytes_{};
    std::pmr::monotonic_buffer_resource backing_{
        bytes_.data(), bytes_.size(), std::pmr::null_memory_resource()};
public:
    std::size_t allocations = 0, releases = 0;
private:
    void* do_allocate(std::size_t n, std::size_t a) override {
        auto* p = backing_.allocate(n, a);
        ++allocations;
        return p;
    }
    void do_deallocate(void* p, std::size_t n, std::size_t a) override {
        ++releases;
        backing_.deallocate(p, n, a);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }
};
struct GuestRetirement {
    Frame frame{};
    OresActorI64Heap* heap = nullptr;
    OresActorLoan loan{};
    RetirementFence::Execution execution;
    std::atomic<bool> entered{false}, release_slice{false};
    unsigned cleanup = 0;
};
MultiActorCarrier::Outcome retirement_slice(
        void* raw, MultiActorCarrier::Message message,
        MultiActorCarrier::Cause cause, std::uint64_t fuel) noexcept {
    auto& s = *static_cast<GuestRetirement*>(raw);
    REQUIRE(cause == MultiActorCarrier::Cause::initial && message.sequence == 1);
    REQUIRE(s.execution.valid() && fuel == 32);
    auto turn = ores_actor_i64_heap_enter(s.heap, 701, 1);
    const auto slot = ores_actor_i64_heap_new(s.heap, turn, 42);
    REQUIRE(ores_actor_i64_heap_read(s.heap, turn, slot) == 42);
    s.loan = ores_actor_i64_heap_borrow(s.heap, turn, slot);
    ores_actor_i64_heap_leave(s.heap, turn);
    oreslang_rt_slow_frame_init(&s.frame);
    REQUIRE(oreslang_rt_slow_frame_step(&s.frame, fuel) == 1);
    REQUIRE(s.frame.state == 1 && s.frame.count > 0 && s.frame.count <= fuel);
    s.entered.store(true, std::memory_order_release);
    // Hold the already-admitted slice until CONTROL is accepted. No sleep
    // or timing inference is used to establish the cancellation order.
    while (!s.release_slice.load(std::memory_order_acquire))
        std::this_thread::yield();
    return MultiActorCarrier::Outcome::cooperate;
}
void retirement_cancel(void* raw, MultiActorCarrier::Message message,
                       bool had_active) noexcept {
    auto& s = *static_cast<GuestRetirement*>(raw);
    REQUIRE(had_active && message.sequence == 1 && s.frame.state == 1);
    oreslang_rt_slow_frame_cancel(&s.frame);
    REQUIRE(s.frame.state == 3);
    ores_actor_i64_heap_retire(s.heap);
    REQUIRE(s.execution.close());
    ++s.cleanup;
}
void test_compiled_guest_split_retirement() {
    RetirementMetadata metadata;
    RetirementFence::Ticket stale;
    {
        RetirementFence fence(std::allocator_arg,
            std::pmr::polymorphic_allocator<std::byte>(&metadata), 1);
        GuestRetirement state;
        state.heap = ores_actor_i64_heap_open(701, 1, 2);
        REQUIRE(state.heap != nullptr);
        auto pending = fence.try_register_continuation(1);
        auto runnable = fence.try_register_continuation(1);
        REQUIRE(pending.status == RetirementFence::AdmissionStatus::accepted);
        REQUIRE(runnable.status == RetirementFence::AdmissionStatus::accepted);
        stale = pending.ticket;
        state.execution = fence.try_claim(runnable.ticket);
        REQUIRE(state.execution.valid());
        {
            MultiActorCarrier carrier(32);
            const auto actor = carrier.register_actor(&state, retirement_slice, retirement_cancel);
            auto producer = carrier.producer();
            carrier.start();
            REQUIRE(producer.try_send(actor, {1, 0}));
            REQUIRE(until([&] { return state.entered.load(std::memory_order_acquire); }, 2s));
            REQUIRE(producer.request_cancel(actor));
            REQUIRE(fence.close() && !fence.retirement_ready());
            REQUIRE(!stale.active());
            state.release_slice.store(true, std::memory_order_release);
            REQUIRE(until([&] { return carrier.actor_stats(actor).retired; }, 2s));
            carrier.join();
            const auto stats = carrier.stats();
            REQUIRE(stats.accepted == 1 && stats.completed == 0 && stats.abandoned == 1);
            REQUIRE(stats.cancelled_active == 1 && stats.protocol_failures == 0);
            REQUIRE(state.cleanup == 1 && state.frame.state == 3);
            REQUIRE(fence.retirement_ready() && !state.execution.valid());
            REQUIRE(!producer.try_send(actor, {2, 0}));
        }
        // Even after the generated cancellation and actual carrier join,
        // the independent native read loan must retain the payload heap.
        REQUIRE(ores_actor_i64_heap_try_destroy(state.heap) == 0);
        ores_actor_i64_heap_release(state.heap, state.loan);
        REQUIRE(ores_actor_i64_heap_try_destroy(state.heap) == 1);
        state.heap = nullptr;
        REQUIRE(!stale.active() && metadata.releases == 0);
    }
    REQUIRE(!stale.active() && metadata.allocations > 0 && metadata.releases == 0);
    stale = {};
    REQUIRE(metadata.allocations == metadata.releases);
    std::puts("COMPILED_SCALAR_GUEST_SPLIT_RETIREMENT_PASS");
}
}

int main() {
    test_compiled_guest_split_retirement();
    test_tokens_cannot_cross_carrier_lifetimes();
    test_bad_fuel_and_start_constraints();
    test_invalid_outcome_fails_closed();
    test_complete_beats_racing_control(false);
    test_complete_beats_racing_control(true);
    test_saturation_and_concurrent_cancel();
    test_bounded_fairness_cancellation_and_lifetime();
    std::puts("TWO_COMPILED_ACTORS_ONE_REAL_CARRIER_PASS");
    return 0;
}
