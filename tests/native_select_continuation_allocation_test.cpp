// Host-only regression: counts ordinary replaceable C++ new/new[] calls.
// Does not measure malloc, aligned allocation, exception paths or guest code.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <atomic>
#include <barrier>
#include <thread>
#include <cstdlib>
#include <iostream>
#include <new>

static std::atomic<std::size_t> allocations{0};
void* operator new(std::size_t size) {
    allocations.fetch_add(1, std::memory_order_relaxed);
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

static void check(bool ok) { if (!ok) std::abort(); }
static void sequential() {
    using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
    constexpr std::uint64_t rounds = 1000000;
    auto count = [] { return allocations.load(std::memory_order_relaxed); };
    const auto initial = count();
    void* control = ::operator new(16);
    check(count() == initial + 1);
    ::operator delete(control);
    const auto before_setup = count();
    Fence fence;
    const auto after_setup = count();
    check(after_setup > before_setup);
    for (std::uint64_t generation = 1; generation <= rounds; ++generation) {
        auto first = fence.register_continuation(generation);
        auto second = fence.register_continuation(generation);
        check(fence.pending_tickets() == 2);
        auto execution = fence.try_claim(first);
        check(execution.valid() && execution.generation() == generation);
        check(fence.executing() == 1 && fence.pending_tickets() == 1);
        if (generation % 2 == 0) {
            auto other = fence.try_claim(second);
            check(other.valid() && fence.executing() == 2);
            check(other.close());
        } else {
            check(second.close());
        }
        check(execution.close());
        check(fence.pending_tickets() == 0 && fence.executing() == 0);
        check(fence.advance(generation));
    }
    const auto after_loop = count();
    check(after_loop == after_setup);
    check(fence.close() && fence.retirement_ready());
    check(count() == after_loop);
    std::cout << "HOST_ALLOCATION_PASS rounds=" << rounds
              << " setup_new_calls=" << after_setup - before_setup
              << " steady_new_calls=" << after_loop - after_setup << '\n';
}

static void concurrent() {
    using Fence = oreslang::runtime::NativeSelectContinuationFence<1>;
    constexpr std::uint64_t rounds = 100000;
    Fence fence;
    Fence::Ticket ticket;
    Fence::Execution execution;
    bool cancelled = false;
    std::barrier ready(3), start(3), done(3), teardown(3);
    std::thread claimant([&] {
        ready.arrive_and_wait();
        for (std::uint64_t i = 0; i < rounds; ++i) {
            start.arrive_and_wait();
            execution = fence.try_claim(ticket);
            done.arrive_and_wait();
        }
        teardown.arrive_and_wait();
    });
    std::thread canceller([&] {
        ready.arrive_and_wait();
        for (std::uint64_t i = 0; i < rounds; ++i) {
            start.arrive_and_wait();
            cancelled = ticket.close();
            done.arrive_and_wait();
        }
        teardown.arrive_and_wait();
    });
    ready.arrive_and_wait();
    const auto before = allocations.load(std::memory_order_relaxed);
    std::uint64_t claims = 0, cancellations = 0;
    for (std::uint64_t generation = 1; generation <= rounds; ++generation) {
        ticket = fence.register_continuation(generation);
        start.arrive_and_wait();
        done.arrive_and_wait();
        check(execution.valid() != cancelled);
        check(fence.pending_tickets() == 0);
        if (execution.valid()) {
            ++claims;
            check(fence.executing() == 1 && !fence.advance(generation));
            check(execution.close());
        } else {
            ++cancellations;
        }
        check(fence.executing() == 0 && fence.advance(generation));
    }
    check(fence.close() && fence.retirement_ready());
    const auto after = allocations.load(std::memory_order_relaxed);
    teardown.arrive_and_wait();
    claimant.join();
    canceller.join();
    check(after == before && claims + cancellations == rounds);
    std::cout << "HOST_CONCURRENT_ALLOCATION_PASS rounds=" << rounds
              << " claims=" << claims << " cancellations=" << cancellations
              << " steady_new_calls=" << after - before << '\n';
}
int main() {
    sequential();
    concurrent();
}
