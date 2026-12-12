#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <atomic>
#include <array>
#include <cstdint>
#include <functional>
#include <barrier>
#include <thread>
#include <cstdlib>
#include <iostream>
#include <new>
#include <memory_resource>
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

static std::atomic<std::size_t> aligned_calls{0};
void* operator new(std::size_t size, std::align_val_t alignment) {
    aligned_calls.fetch_add(1, std::memory_order_relaxed);
    const auto a = static_cast<std::size_t>(alignment);
    if (a == 0 || (a & (a - 1)) || size > SIZE_MAX - (a - 1))
        throw std::bad_alloc();
    const auto rounded = size ? (size + a - 1) & ~(a - 1) : a;
    if (void* p = std::aligned_alloc(a, rounded)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size, std::align_val_t a) { return ::operator new(size, a); }
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t a) noexcept { ::operator delete(p, a); }
void operator delete(void* p, std::size_t, std::align_val_t a) noexcept { ::operator delete(p, a); }
void operator delete[](void* p, std::size_t, std::align_val_t a) noexcept { ::operator delete(p, a); }

static void check(bool b) { if (!b) std::abort(); }

#ifdef ATTO_LINKER_ALLOC_PROBE
// GNU-compatible linker --wrap counts references from linked objects only.
// It does not intercept allocator calls internal to prebuilt shared libraries.
static std::array<std::atomic<std::size_t>, 5> c_calls{};
extern "C" {
void* __real_malloc(std::size_t);
void* __real_calloc(std::size_t, std::size_t);
void* __real_realloc(void*, std::size_t);
void* __real_aligned_alloc(std::size_t, std::size_t);
int __real_posix_memalign(void**, std::size_t, std::size_t);
void* __wrap_malloc(std::size_t n) {
    c_calls[0].fetch_add(1, std::memory_order_relaxed);
    return __real_malloc(n);
}
void* __wrap_calloc(std::size_t n, std::size_t s) {
    c_calls[1].fetch_add(1, std::memory_order_relaxed);
    return __real_calloc(n, s);
}
void* __wrap_realloc(void* p, std::size_t n) {
    c_calls[2].fetch_add(1, std::memory_order_relaxed);
    return __real_realloc(p, n);
}
void* __wrap_aligned_alloc(std::size_t a, std::size_t n) {
    c_calls[3].fetch_add(1, std::memory_order_relaxed);
    return __real_aligned_alloc(a, n);
}
int __wrap_posix_memalign(void** p, std::size_t a, std::size_t n) {
    c_calls[4].fetch_add(1, std::memory_order_relaxed);
    return __real_posix_memalign(p, a, n);
}
}
static std::array<std::size_t, 5> c_snapshot() {
    std::array<std::size_t, 5> result{};
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = c_calls[i].load(std::memory_order_relaxed);
    return result;
}
static void c_positive_controls() {
    auto before = c_snapshot();
    auto* p = std::malloc(16);
    check(p != nullptr);
    auto* q = std::realloc(p, 32);
    check(q != nullptr);
    std::free(q);
    p = std::calloc(2, 16);
    check(p != nullptr);
    std::free(p);
    p = std::aligned_alloc(64, 64);
    check(p != nullptr);
    std::free(p);
    p = nullptr;
    check(::posix_memalign(&p, 64, 64) == 0 && p != nullptr);
    std::free(p);
    auto after = c_snapshot();
    for (std::size_t i = 0; i < before.size(); ++i)
        check(after[i] == before[i] + 1);
    std::cout << "C_ALLOCATOR_POSITIVE_CONTROLS_PASS count=5\n";
}
#endif

static void sequential() {
    using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
    using Status = Fence::AdmissionStatus;
    Fence f;
    auto count = [] { return calls.load(std::memory_order_relaxed); };
    auto initial = count();
    void* probe = ::operator new(16);
    check(count() == initial + 1);
    ::operator delete(probe);
    auto aligned_initial = aligned_calls.load(std::memory_order_relaxed);
    void* aligned_probe = ::operator new(65, std::align_val_t{64});
    check(aligned_calls.load(std::memory_order_relaxed) == aligned_initial + 1);
    check(reinterpret_cast<std::uintptr_t>(aligned_probe) % 64 == 0);
    ::operator delete(aligned_probe, std::align_val_t{64});
    auto before = count();
    auto aligned_before = aligned_calls.load(std::memory_order_relaxed);
#ifdef ATTO_LINKER_ALLOC_PROBE
    const auto c_before = c_snapshot();
#endif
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
    auto aligned_after = aligned_calls.load(std::memory_order_relaxed);
#ifdef ATTO_LINKER_ALLOC_PROBE
    check(c_snapshot() == c_before);
#endif
    check(before == after && aligned_before == aligned_after);
    bool legacy = false;
    try { (void)f.register_continuation(rounds+1); }
    catch (const std::logic_error&) { legacy = true; }
    check(legacy);
    std::cout << "PASS rounds=" << rounds << " ordinary_new_calls=" << after-before << " aligned_new_calls=" << aligned_after-aligned_before << '\n';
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
    const auto aligned_before = aligned_calls.load(std::memory_order_relaxed);
#ifdef ATTO_LINKER_ALLOC_PROBE
    const auto c_before = c_snapshot();
#endif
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
    const auto aligned_after = aligned_calls.load(std::memory_order_relaxed);
#ifdef ATTO_LINKER_ALLOC_PROBE
    check(c_snapshot() == c_before);
#endif
    teardown.arrive_and_wait();
    a.join(); b.join();
    check(after == before && aligned_after == aligned_before);
    std::cout << "CONCURRENT_PASS rounds=" << rounds
              << " ordinary_new_calls=" << after-before << " aligned_new_calls=" << aligned_after-aligned_before << '\n';
}
static void generation_boundary() {
    using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
    using Status = Fence::AdmissionStatus;
    using Advance = Fence::AdvanceStatus;
    constexpr auto last = std::numeric_limits<std::uint64_t>::max();
    Fence f(last - 1);
    const auto before = calls.load(std::memory_order_relaxed);
    const auto aligned_before = aligned_calls.load(std::memory_order_relaxed);
#ifdef ATTO_LINKER_ALLOC_PROBE
    const auto c_before = c_snapshot();
#endif
    auto old = f.try_register_continuation(last - 1);
    check(old.status == Status::accepted && old.ticket.active());
    check(f.try_advance(last - 2) == Advance::stale_generation && old.ticket.active());
    check(f.try_advance(last - 1) == Advance::advanced && f.generation() == last);
    check(!old.ticket.active() && !old.ticket.close());
    auto current = f.try_register_continuation(last);
    check(current.status == Status::accepted && current.ticket.active());
    check(!f.try_claim(old.ticket).valid());
    auto running = f.try_claim(current.ticket);
    check(running.valid() && running.generation() == last);
    check(f.try_advance(last - 1) == Advance::stale_generation);
    check(f.try_advance(last) == Advance::execution_retained);
    auto queued = f.try_register_continuation(last);
    check(queued.status == Status::accepted && queued.ticket.active());
    check(running.close() && !running.close());
    for (unsigned i = 0; i < 100000; ++i) {
        check(f.try_advance(last) == Advance::generation_exhausted);
        check(f.generation() == last && f.pending_tickets() == 1 && queued.ticket.active());
    }
    auto final_execution = f.try_claim(queued.ticket);
    check(final_execution.valid());
    check(f.close() && !f.retirement_ready());
    auto denied = f.try_register_continuation(last - 1);
    check(denied.status == Status::closed && !denied.ticket.active());
    check(f.try_advance(last - 1) == Advance::closed);
    check(f.try_advance(last) == Advance::closed);
    check(final_execution.close() && f.retirement_ready());
    check(calls.load(std::memory_order_relaxed) == before);
    check(aligned_calls.load(std::memory_order_relaxed) == aligned_before);
#ifdef ATTO_LINKER_ALLOC_PROBE
    check(c_snapshot() == c_before);
#endif
    // The compatibility exception is intentionally outside the measurement.
    Fence legacy(last);
    auto pending = legacy.register_continuation(last);
    bool exhausted = false;
    try { (void)legacy.advance(last); }
    catch (const std::overflow_error&) { exhausted = true; }
    check(exhausted && legacy.generation() == last && pending.active());
    check(legacy.close() && legacy.retirement_ready());
    std::cout << "GENERATION_STATUS_PASS exhaustion_checks=100000 measured_allocation_calls=0\n";
}
static void ownership_boundary() {
    using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
    using Status = Fence::AdmissionStatus;
    using Advance = Fence::AdvanceStatus;
    Fence a, b;
    auto first = a.try_register_continuation(1);
    auto peer = b.try_register_continuation(1);
    check(first.status == Status::accepted && peer.status == Status::accepted);
    check(!b.try_claim(first.ticket).valid() && !a.try_claim(peer.ticket).valid());
    check(first.ticket.active() && peer.ticket.active());
    auto alias = first.ticket;
    auto x = a.try_claim(first.ticket);
    check(x.valid() && !alias.active() && !alias.close());
    auto second = a.try_register_continuation(1);
    check(second.status == Status::accepted && !alias.close());
    auto y = a.try_claim(second.ticket);
    check(y.valid() && a.executing() == 2);
    auto moved = std::move(x);
    check(moved.valid() && !x.valid() && !x.close() && a.executing() == 2);
    moved = std::move(y);
    check(moved.valid() && !y.valid() && !y.close() && a.executing() == 1);
    check(a.close() && !a.retirement_ready());
    check(a.try_advance(1) == Advance::closed);
    check(moved.close() && !moved.close() && a.retirement_ready());
    check(peer.ticket.active() && b.pending_tickets() == 1 && b.executing() == 0);
    check(peer.ticket.close() && b.close() && b.retirement_ready());
    Fence::Ticket orphan;
    Fence::Execution retained;
    {
        Fence owner;
        auto queued = owner.try_register_continuation(1);
        auto loan = owner.try_register_continuation(1);
        check(queued.status == Status::accepted && loan.status == Status::accepted);
        orphan = queued.ticket;
        retained = owner.try_claim(loan.ticket);
        check(orphan.active() && retained.valid());
    }
    check(!orphan.active() && !orphan.close());
    check(retained.valid() && retained.close() && !retained.close());
    std::cout << "OWNERSHIP_BOUNDARY_PASS\n";
}
// Local bounded storage; no upstream heap fallback. The resource outlives
// all weak and strong handles, so control-block deallocation is observable.
class BoundedResource final : public std::pmr::memory_resource {
    alignas(std::max_align_t) std::array<std::byte, 4096> bytes_{};
    std::pmr::monotonic_buffer_resource backing_{
        bytes_.data(), bytes_.size(), std::pmr::null_memory_resource()};
public:
    std::size_t allocations = 0, deallocations = 0, requested = 0;
private:
    void* do_allocate(std::size_t n, std::size_t alignment) override {
        auto* p = backing_.allocate(n, alignment);
        ++allocations;
        requested += n;
        return p;
    }
    void do_deallocate(void* p, std::size_t n, std::size_t alignment) override {
        ++deallocations;
        backing_.deallocate(p, n, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }
};
static void allocator_storage() {
    using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
    using Status = Fence::AdmissionStatus;
    constexpr unsigned rounds = 1000;
    std::size_t resource_allocations = 0, resource_deallocations = 0, bytes = 0;
    const auto before = calls.load(std::memory_order_relaxed);
    const auto aligned_before = aligned_calls.load(std::memory_order_relaxed);
#ifdef ATTO_LINKER_ALLOC_PROBE
    const auto c_before = c_snapshot();
#endif
    for (unsigned i = 0; i < rounds; ++i) {
        BoundedResource resource;
        std::pmr::polymorphic_allocator<std::byte> alloc(&resource);
        Fence::Ticket queued, alias;
        Fence::Execution retained;
        {
            Fence owner(std::allocator_arg, alloc, 7);
            check(resource.allocations > 0 && resource.deallocations == 0);
            auto a = owner.try_register_continuation(7);
            auto b = owner.try_register_continuation(7);
            check(a.status == Status::accepted && b.status == Status::accepted);
            queued = a.ticket;
            alias = queued;
            retained = owner.try_claim(b.ticket);
            check(retained.valid() && queued.active());
            check(owner.close() && !owner.retirement_ready());
            check(!queued.active());
        }
        check(resource.deallocations == 0 && retained.valid());
        check(retained.close() && !retained.close());
        check(resource.deallocations == 0 && !queued.active() && !alias.active());
        queued = {};
        check(resource.deallocations == 0);
        alias = {};
        check(resource.deallocations == resource.allocations);
        resource_allocations += resource.allocations;
        resource_deallocations += resource.deallocations;
        bytes += resource.requested;
    }
    check(calls.load(std::memory_order_relaxed) == before);
    check(aligned_calls.load(std::memory_order_relaxed) == aligned_before);
#ifdef ATTO_LINKER_ALLOC_PROBE
    check(c_snapshot() == c_before);
#endif
    // Failure checks are outside the allocation measurement.
    BoundedResource invalid_resource;
    bool invalid = false;
    try {
        Fence bad(std::allocator_arg,
                  std::pmr::polymorphic_allocator<std::byte>(&invalid_resource), 0);
    } catch (const std::invalid_argument&) { invalid = true; }
    check(invalid && invalid_resource.allocations == 0);
    bool exhausted = false;
    try {
        Fence bad(std::allocator_arg,
                  std::pmr::polymorphic_allocator<std::byte>(std::pmr::null_memory_resource()), 1);
    } catch (const std::bad_alloc&) { exhausted = true; }
    check(exhausted);
    std::cout << "ALLOCATOR_STORAGE_PASS rounds=" << rounds
              << " resource_allocations=" << resource_allocations
              << " resource_deallocations=" << resource_deallocations
              << " resource_bytes=" << bytes << " measured_external_calls=0\n";
}

int main() {
    #ifdef ATTO_LINKER_ALLOC_PROBE
    c_positive_controls();
    #endif
    generation_boundary();
    ownership_boundary();
    allocator_storage();
    sequential();
    concurrent();
    #ifdef ATTO_LINKER_ALLOC_PROBE
    std::cout << "C_ALLOCATOR_MEASURED_LOOPS_PASS calls=0\n";
    #endif
}
