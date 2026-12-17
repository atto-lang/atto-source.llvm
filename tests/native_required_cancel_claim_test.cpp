#include "oreslang/runtime/NativeRequiredOperationScope.hpp"
#include <atomic>
#include <cassert>
#include <iostream>
#include <thread>
#include <type_traits>
#include <vector>
using Scope = oreslang::runtime::NativeRequiredOperationScope<2>;
using Outcome = Scope::Outcome;
static_assert(!std::is_copy_constructible_v<Scope::CancellationClaim>);
int main() {
    {
        Scope s; auto a = s.admit(); assert(a); assert(!a->claim_cancellation());
        auto stale = *a; assert(a->settle(Outcome::Ok)); assert(a->retire());
        auto b = s.admit(); assert(b); assert(s.request_cancel());
        assert(!stale.claim_cancellation()); auto claim = b->claim_cancellation(); assert(claim);
        assert(!b->claim_cancellation()); assert(s.snapshot().cancellation_deliveries == 1);
        assert(b->settle(Outcome::Cancelled)); assert(b->retire());
        assert(s.snapshot().pending == 0 && !s.snapshot().drained);
        auto moved = std::move(*claim); assert(!claim->complete());
        assert(moved.complete(true)); assert(!moved.complete());
        assert(s.snapshot().drained && s.snapshot().faults == 1);
    }
    {
        Scope s; auto a = s.admit(); assert(a); s.request_cancel();
        { auto claim = a->claim_cancellation(); assert(claim); }
        assert(s.snapshot().faults == 1 && s.snapshot().pending == 1);
        assert(!a->claim_cancellation()); assert(a->settle(Outcome::Cancelled)); assert(a->retire());
        assert(s.snapshot().drained);
    }
    for (int round = 0; round < 200; ++round) {
        Scope s; auto a = s.admit(); assert(a); s.request_cancel();
        std::atomic<unsigned> claimed{0}; std::atomic<bool> go{false};
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i) threads.emplace_back([&, lease = *a] {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            if (auto claim = lease.claim_cancellation()) {
                ++claimed;
                assert(lease.settle(Outcome::Cancelled)); assert(lease.retire());
                assert(!s.snapshot().drained); assert(claim->complete());
            }
        });
        go.store(true, std::memory_order_release);
        for (auto& t : threads) t.join();
        const auto r = s.snapshot(); assert(claimed == 1 && r.drained && r.faults == 0 && r.cancellation_deliveries == 0);
    }
    std::cout << "native cancellation claim: 200 concurrent rounds passed\n";
}
