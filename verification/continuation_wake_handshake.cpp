// Host reference only: arm before callback publication, release after physical exit.
#include <atomic>
#include <barrier>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <thread>
#include <vector>

class Handshake {
    enum Phase : uint64_t { ready, running, parked, terminal };
    static constexpr uint64_t armed = 4, pending = 8, cancelled = 16;
    static constexpr uint64_t flags = 31, max_gen = UINT64_MAX >> 5;
    std::atomic<uint64_t> state{ready};
    static uint64_t gen(uint64_t s) { return s >> 5; }
    static Phase phase(uint64_t s) { return Phase(s & 3); }
    bool cas(uint64_t& s, uint64_t n) {
        return state.compare_exchange_weak(s, n, std::memory_order_acq_rel, std::memory_order_acquire);
    }
public:
    uint64_t claim() {
        auto s = state.load(std::memory_order_acquire);
        for (;;) {
            if (phase(s) != ready || gen(s) == max_gen) return 0;
            auto n = ((gen(s) + 1) << 5) | running;
            if (cas(s, n)) return gen(n);
        }
    }
    bool arm(uint64_t token) {
        auto s = state.load(std::memory_order_acquire);
        for (;;) {
            if (phase(s) != running || gen(s) != token || (s & (armed | cancelled))) return false;
            if (cas(s, s | armed)) return true;
        }
    }
    bool wake(uint64_t token) {
        auto s = state.load(std::memory_order_acquire);
        for (;;) {
            if (gen(s) != token || (s & (pending | cancelled))) return false;
            uint64_t n;
            if (phase(s) == running && (s & armed)) n = s | pending;
            else if (phase(s) == parked) n = (s & ~flags) | ready;
            else return false;
            if (cas(s, n)) return true;
        }
    }
    // Caller must have completed physical guest execution before calling release.
    bool release(uint64_t token) {
        auto s = state.load(std::memory_order_acquire);
        for (;;) {
            if (phase(s) != running || gen(s) != token || !(s & (armed | cancelled))) return false;
            auto p = (s & cancelled) ? terminal : (s & pending) ? ready : parked;
            if (cas(s, (s & ~flags) | p)) return true;
        }
    }
    bool cancel() {
        auto s = state.load(std::memory_order_acquire);
        for (;;) {
            if (phase(s) == terminal || (s & cancelled)) return false;
            auto n = phase(s) == running ? s | cancelled : (s & ~flags) | terminal;
            if (cas(s, n)) return true;
        }
    }
};

int main() {
    constexpr int rounds = 2000;
    Handshake early;
    auto token = early.claim();
    assert(token == 1 && !early.wake(token));
    assert(early.arm(token) && !early.arm(token));
    assert(early.wake(token) && !early.wake(token));
    assert(!early.claim()); // still physically running
    assert(early.release(token));
    assert(early.claim() == 2 && !early.wake(token) && !early.release(token));
    Handshake late;
    token = late.claim(); assert(late.arm(token) && late.release(token));
    assert(!late.claim() && late.wake(token) && late.claim() == 2);
    Handshake cancelled;
    token = cancelled.claim(); assert(cancelled.arm(token) && cancelled.wake(token));
    assert(cancelled.cancel() && cancelled.release(token) && !cancelled.claim());
    std::vector<Handshake> slots(rounds);
    std::barrier gate(2);
    std::thread notifier([&]{
        for (auto& slot : slots) {
            gate.arrive_and_wait();
            assert(slot.wake(1));
            assert(!slot.wake(1));
            gate.arrive_and_wait();
        }
    });
    for (auto& slot : slots) {
        assert(slot.claim() == 1 && slot.arm(1));
        gate.arrive_and_wait();
        assert(slot.release(1));
        gate.arrive_and_wait();
        assert(slot.claim() == 2 && !slot.wake(1));
    }
    notifier.join();
    std::cout << "WAKE_HANDSHAKE_HOST_PASS races=2000 early_late_cancel_controls=3\n";
}
