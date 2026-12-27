#include "oreslang/runtime/HardRealtimeTimerQueue.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <thread>
#ifdef NDEBUG
#error assertions required
#endif

namespace rt = oreslang::runtime::realtime;

template<class T>
void exhaust() {
    constexpr auto top = std::numeric_limits<T>::max();
    std::atomic<T> source{static_cast<T>(top - 128)};
    std::array<std::uint64_t, 256> results{};
    std::array<std::thread, 8> workers;
    for (unsigned i = 0; i < workers.size(); ++i)
        workers[i] = std::thread([&, i] {
            for (unsigned j = i; j < results.size(); j += workers.size())
                results[j] = rt::detail::reserve_timer_domain(source);
        });
    for (auto& worker : workers) worker.join();
    std::sort(results.begin(), results.end());
    for (unsigned i = 0; i < 128; ++i) {
        assert(results[i] == 0);
        assert(results[i+128] == top - 128 + i);
    }
    assert(source.load() == top);
    assert(rt::detail::reserve_timer_domain(source) == 0);
    source.store(0);
    assert(rt::detail::reserve_timer_domain(source) == 0);
}

int main() {
    exhaust<std::uint32_t>();
    if constexpr (std::atomic<std::uint64_t>::is_always_lock_free)
        exhaust<std::uint64_t>();
    using A = rt::HardRealtimeTimerQueue<1>;
    using B = rt::HardRealtimeTimerQueue<2>;
    A a;
    B b;
    A::Handle x{};
    B::Handle y{};
    assert(a.arm_after(0, 1, 1, 1, 0, x) == A::Status::Ok);
    assert(b.arm_after(0, 1, 1, 1, 0, y) == B::Status::Ok);
    assert(x.domain != y.domain);
}
