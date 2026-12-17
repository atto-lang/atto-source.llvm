#include "oreslang/runtime/NativeRequiredOperationScope.hpp"
#include <atomic>
#include <cassert>
#include <iostream>
#include <thread>
#include <vector>
using Scope = oreslang::runtime::NativeRequiredOperationScope<2>;
using Outcome = Scope::Outcome;
int main() {
    {
        Scope s; auto a = s.admit(); assert(a); auto stale = *a; auto copied = std::move(stale);
        auto b = a->admit_child(); assert(b); assert(!s.admit());
        s.seal(); assert(!s.admit()); assert(!a->retire());
        assert(a->settle(Outcome::Ok)); assert(!a->admit_child());
        assert(a->retire()); auto c = b->admit_child(); assert(c);
        assert(!stale.settle(Outcome::Fault)); assert(!copied.retire());
        assert(!s.snapshot().drained); assert(s.request_cancel());
        assert(!s.request_cancel()); assert(b->cancellation_requested());
        assert(!b->admit_child()); assert(b->settle(Outcome::Cancelled));
        assert(b->retire()); assert(!s.snapshot().drained);
        assert(c->settle(Outcome::Fault)); assert(c->retire());
        auto r = s.snapshot(); assert(r.drained && r.pending == 0 && r.faults == 1);
    }
    for (int round = 0; round < 100; ++round) {
        Scope s; auto a = s.admit(); assert(a);
        std::atomic<unsigned> settlements{0}, retirements{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i) threads.emplace_back([&, lease = *a] {
            if (lease.settle(Outcome::Fault)) ++settlements;
            if (lease.retire()) ++retirements;
        });
        s.seal(); for (auto& t : threads) t.join();
        assert(settlements == 1 && retirements == 1);
        auto r = s.snapshot(); assert(r.drained && r.faults == 1);
    }
    for (int round = 0; round < 100; ++round) {
        Scope s; auto a = s.admit(); assert(a);
        std::optional<Scope::Lease> child;
        std::thread t([&]{child = a->admit_child();});
        std::thread u([&]{s.request_cancel();});
        t.join(); u.join();
        if (child) {assert(child->cancellation_requested()); assert(child->settle(Outcome::Cancelled)); assert(child->retire());}
        assert(!a->admit_child()); assert(a->settle(Outcome::Cancelled)); assert(a->retire());
        assert(s.snapshot().drained);
    }
    std::cout << "required scope: 200 concurrent rounds passed\n";
}
