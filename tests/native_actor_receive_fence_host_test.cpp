#include "oreslang/runtime/NativeActorReceiveFence.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <iostream>
#include <optional>
#include <set>
#include <thread>
#include <tuple>
#include <vector>

using oreslang::runtime::NativeActorReceiveFence;
using Lease = NativeActorReceiveFence::ReceiveLease;
enum Action { enter0, enter1, release0, release1, graceful, force, begin, finish };
struct Ref {
    unsigned active = 0; // bit per held receipt
    int stop = 0; // 0 live, 1 graceful, 2 forced
    int hook = 0; // 0 never started, 1 active, 2 finished
    auto key() const { return std::make_tuple(active, stop, hook); }
    bool ready() const { return stop != 0 && active == 0 && hook != 1 && (stop == 2 || hook == 2); }
    bool step(Action a) {
        if (a == enter0 || a == enter1) {
            unsigned bit = 1u << (a - enter0);
            if (stop || active & bit) return false;
            active |= bit; return true;
        }
        if (a == release0 || a == release1) {
            active &= ~(1u << (a - release0)); return true;
        }
        if (a == graceful) { if (!stop) stop = 1; return true; }
        if (a == force) { stop = 2; return true; }
        if (a == begin) {
            if (stop != 1 || active || hook) return false;
            hook = 1; return true;
        }
        if (hook != 1) return false;
        hook = 2; return true;
    }
};
struct Host {
    NativeActorReceiveFence fence{7, 3, 2};
    std::array<std::optional<Lease>, 2> leases;
    bool step(Action a) {
        if (a == enter0 || a == enter1) {
            auto& l = leases[a - enter0];
            if (l) return false; // this lane already owns a receipt
            l = fence.try_enter(7, 3); return l.has_value();
        }
        if (a == release0 || a == release1) { leases[a - release0].reset(); return true; }
        if (a == graceful || a == force) { fence.seal_stop(a == graceful); return true; }
        if (a == begin) return fence.try_begin_teardown();
        try { fence.finish_teardown(); return true; }
        catch (const std::logic_error&) { return false; }
    }
    void check(const Ref& r) const {
        assert(fence.active_receives() == unsigned(bool(r.active & 1)) + unsigned(bool(r.active & 2)));
        assert(fence.ready_for_reclamation() == r.ready());
    }
};
static void checked_step(Host& h, Ref& r, Action a) {
    const bool expected = r.step(a);
    const bool actual = h.step(a);
    assert(actual == expected);
    h.check(r);
}
static void exhaustive() {
    using Trace = std::vector<Action>;
    std::vector<Trace> queue(1);
    std::set<decltype(Ref{}.key())> seen{Ref{}.key()};
    unsigned transitions = 0;
    for (std::size_t i=0; i<queue.size(); ++i) {
        const auto trace = queue[i];
        for (unsigned a=enter0; a<=finish; ++a) {
            Host h; Ref r;
            h.check(r);
            for (auto op : trace) checked_step(h,r,op);
            checked_step(h,r,Action(a)); ++transitions;
            if (seen.insert(r.key()).second) {
                auto next = trace; next.push_back(Action(a)); queue.push_back(std::move(next));
            }
        }
    }
    assert(seen.size() == 16 && transitions == 128);
    std::cout << "FENCE_MODEL states=" << seen.size() << " transitions=" << transitions << '\n';
}
static void lifetime_and_identity() {
    for (auto pair : {std::pair<std::uint64_t,std::uint64_t>{0,3},{7,0}}) {
        try { NativeActorReceiveFence bad(pair.first,pair.second,2); assert(false); }
        catch (const std::invalid_argument&) {}
    }
    for (auto cap : {0u,4097u}) {
        try { NativeActorReceiveFence bad(7,3,cap); assert(false); }
        catch (const std::invalid_argument&) {}
    }
    std::optional<Lease> outside;
    {
        NativeActorReceiveFence fence(7,3,2);
        for (auto pair : {std::pair<std::uint64_t,std::uint64_t>{8,3},{7,2}}) {
            try { (void)fence.try_enter(pair.first,pair.second); assert(false); }
            catch (const std::invalid_argument&) {}
        }
        assert(fence.active_receives() == 0);
        auto a = fence.try_enter(7,3), b = fence.try_enter(7,3);
        assert(a && b && !fence.try_enter(7,3));
        *a = std::move(*b); // replaces and retires exactly one lease
        b->release(); // moved-from, idempotent
        assert(fence.active_receives() == 1);
        outside = std::move(a);
        fence.seal_stop(true);
        assert(!fence.ready_for_reclamation() && !fence.try_begin_teardown());
    }
    outside->release(); outside->release(); outside.reset();
}
static void concurrent_stop() {
    constexpr unsigned rounds=128, workers=8;
    for (unsigned round=0; round<rounds; ++round) {
        NativeActorReceiveFence fence(7,3,3);
        std::atomic<unsigned> attempted{0}, held{0};
        std::atomic<bool> start{false}, sealed{false};
        std::array<std::thread,workers> threads;
        for (auto& t : threads) t = std::thread([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            auto lease = fence.try_enter(7,3);
            if (lease) held.fetch_add(1,std::memory_order_relaxed);
            attempted.fetch_add(1,std::memory_order_release);
            while (!sealed.load(std::memory_order_acquire)) std::this_thread::yield();
            assert(!fence.try_enter(7,3));
        });
        start.store(true,std::memory_order_release);
        if (round % 2 == 0) {
            while (attempted.load(std::memory_order_acquire) != workers) std::this_thread::yield();
            assert(held.load() == 3 && fence.active_receives() == 3);
        }
        fence.seal_stop(false);
        sealed.store(true,std::memory_order_release);
        for (auto& t : threads) t.join();
        assert(held.load() <= 3 && fence.active_receives() == 0 && fence.ready_for_reclamation());
        fence.seal_stop(true); // never upgrade force to graceful
        assert(!fence.try_begin_teardown() && fence.ready_for_reclamation());
    }
    std::cout << "FENCE_CONCURRENCY rounds=" << rounds << " workers=" << workers << '\n';
}
int main() {
    exhaustive(); lifetime_and_identity(); concurrent_stop();
    std::cout << "NATIVE_RECEIVE_FENCE_HOST_PASS; not connected to guest lowering\n";
}
