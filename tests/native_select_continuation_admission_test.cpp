#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <atomic>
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
int main() {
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
