#include "oreslang/runtime/NativeActorReceiveFence.hpp"

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using oreslang::runtime::NativeActorReceiveFence;
static void need(bool ok) { if (!ok) std::abort(); }

static void capacities() {
    for (unsigned cap : {1u,2u,3u,64u,4096u}) {
        NativeActorReceiveFence fence(7,3,cap);
        std::vector<NativeActorReceiveFence::ReceiveLease> leases;
        leases.reserve(cap);
        for (unsigned i=0; i<cap; ++i) {
            auto lease=fence.try_enter(7,3);
            need(lease.has_value()); leases.push_back(std::move(*lease));
        }
        need(fence.active_receives()==cap && !fence.try_enter(7,3));
        leases.pop_back();
        auto replacement=fence.try_enter(7,3);
        need(replacement.has_value()); leases.push_back(std::move(*replacement));
        fence.seal_stop(false);
        need(!fence.try_enter(7,3) && !fence.ready_for_reclamation());
        while (!leases.empty()) {
            leases.pop_back();
            need(fence.active_receives()==leases.size());
            need(fence.ready_for_reclamation()==leases.empty());
        }
        fence.seal_stop(true);
        need(fence.ready_for_reclamation() && !fence.try_begin_teardown());
    }
}

static void race_teardown_and_force() {
    constexpr unsigned rounds=128;
    for (unsigned i=0; i<rounds; ++i) {
        NativeActorReceiveFence fence(7,3,2);
        fence.seal_stop(true);
        std::atomic<bool> start{false};
        bool first=false,second=false;
        auto wait=[&]{while (!start.load(std::memory_order_acquire)) std::this_thread::yield();};
        std::thread a([&]{wait(); first=fence.try_begin_teardown();});
        std::thread b([&]{wait(); second=fence.try_begin_teardown();});
        std::thread force([&]{wait(); fence.seal_stop(false);});
        start.store(true,std::memory_order_release);
        a.join(); b.join(); force.join();
        need(!(first && second));
        need(!fence.try_enter(7,3) && !fence.try_begin_teardown());
        if (first || second) {
            need(!fence.ready_for_reclamation()); // force does not finish callback
            fence.finish_teardown();
        }
        need(fence.ready_for_reclamation());
        try { fence.finish_teardown(); std::abort(); }
        catch (const std::logic_error&) {}
        fence.seal_stop(true);
        need(fence.ready_for_reclamation() && !fence.try_begin_teardown());
    }
    // Deterministic positive coverage of the running-hook force case.
    NativeActorReceiveFence fence(7,3,1);
    fence.seal_stop(true); need(fence.try_begin_teardown());
    std::thread force([&]{fence.seal_stop(false);}); force.join();
    need(!fence.ready_for_reclamation());
    fence.finish_teardown(); need(fence.ready_for_reclamation());
}
int main() {
    capacities(); race_teardown_and_force();
    std::cout << "NATIVE_RECEIVE_FENCE_TEARDOWN_PASS capacities=5 races=128 forced_running_hook=1\n";
}
