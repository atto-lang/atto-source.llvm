#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <atomic>
#include <barrier>
#include <thread>
#include <cstdlib>
#include <iostream>
#include <new>
static std::atomic<std::size_t> calls{0};
void* operator new(std::size_t size) {
    calls.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }
static void check(bool b) { if (!b) std::abort(); }
static void sequential() {
    using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
    using Status = Fence::AdmissionStatus;
    Fence f;
    auto count = [] { return calls.load(std::memory_order_relaxed); };
    auto initial = count();
    void* probe = ::operator new(16);
    check(count() == initial + 1);
    ::operator delete(probe);
    auto before = count();
    constexpr std::uint64_t rounds = 1000000;
    for (std::uint64_t g = 1; g <= rounds; ++g) {
        auto a = f.try_register_continuation(g);
        auto b = f.try_register_continuation(g);
        check(a.status == Status::accepted && b.status == Status::accepted);
        auto rejected = f.try_register_continuation(g);
        check(rejected.status == Status::capacity_exhausted && !rejected.ticket.active());
        auto e = f.try_claim(a.ticket);
        check(e.valid());
        rejected = f.try_register_continuation(g);
        check(rejected.status == Status::capacity_exhausted && !rejected.ticket.active());
        check(f.pending_tickets() == 1 && f.executing() == 1);
        rejected = f.try_register_continuation(g-1);
        check(rejected.status == Status::stale_generation && !rejected.ticket.active());
        check(b.ticket.close());
        auto c = f.try_register_continuation(g);
        check(c.status == Status::accepted && c.ticket.close());
        check(e.close() && f.advance(g));
    }
    check(f.close() && f.retirement_ready());
    auto rejected = f.try_register_continuation(rounds+1);
    check(rejected.status == Status::closed && !rejected.ticket.active());
    auto after = count();
    check(before == after);
    bool legacy = false;
    try { (void)f.register_continuation(rounds+1); }
    catch (const std::logic_error&) { legacy = true; }
    check(legacy);
    std::cout << "PASS rounds=" << rounds << " ordinary_new_calls=" << after-before << '\n';
}

static void concurrent() {
    using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
    using Status = Fence::AdmissionStatus;
    constexpr std::uint64_t rounds = 100000;
    Fence f;
    Fence::Admission left{Status::closed, {}}, right{Status::closed, {}};
    std::uint64_t generation = 1;
    std::barrier ready(3), start(3), done(3), teardown(3);
    auto worker = [&](Fence::Admission& result) {
        ready.arrive_and_wait();
        for (std::uint64_t i = 0; i < rounds; ++i) {
            start.arrive_and_wait();
            result = f.try_register_continuation(generation);
            done.arrive_and_wait();
        }
        teardown.arrive_and_wait();
    };
    std::thread a(worker, std::ref(left)), b(worker, std::ref(right));
    ready.arrive_and_wait();
    const auto before = calls.load(std::memory_order_relaxed);
    for (generation = 1; generation <= rounds; ++generation) {
        auto pinned = f.try_register_continuation(generation);
        check(pinned.status == Status::accepted);
        auto execution = f.try_claim(pinned.ticket);
        check(execution.valid());
        start.arrive_and_wait();
        done.arrive_and_wait();
        const bool l = left.status == Status::accepted;
        const bool r = right.status == Status::accepted;
        check(l != r);
        auto& accepted = l ? left : right;
        auto& denied = l ? right : left;
        check(denied.status == Status::capacity_exhausted && !denied.ticket.active());
        check(f.pending_tickets() == 1 && f.executing() == 1);
        check(accepted.ticket.active() && accepted.ticket.close());
        check(!accepted.ticket.active() && !accepted.ticket.close());
        auto retry = f.try_register_continuation(generation);
        check(retry.status == Status::accepted && retry.ticket.close());
        check(!f.advance(generation));
        check(execution.close() && f.advance(generation));
        check(f.executing() == 0 && f.pending_tickets() == 0);
    }
    check(f.close() && f.retirement_ready());
    const auto after = calls.load(std::memory_order_relaxed);
    teardown.arrive_and_wait();
    a.join(); b.join();
    check(after == before);
    std::cout << "CONCURRENT_PASS rounds=" << rounds
              << " ordinary_new_calls=" << after-before << '\n';
}
int main() {
    sequential();
    concurrent();
}
