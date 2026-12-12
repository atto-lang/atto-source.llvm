// HOST REFERENCE ONLY: atomic continuation authority, not scheduler wiring.
#include <atomic>
#include <barrier>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <thread>
#include <vector>

class Lease {
public:
    enum Phase : uint64_t { ready, running, parked, terminal };
    static constexpr uint64_t max_gen = UINT64_MAX >> 7;
    static constexpr uint64_t pack(Phase p, uint64_t w, bool c, uint64_t g) {
        return (g << 7) | (uint64_t(c) << 6) | (w << 2) | p;
    }
    static constexpr Phase phase(uint64_t x) { return Phase(x & 3); }
    static constexpr uint64_t worker(uint64_t x) { return (x >> 2) & 15; }
    static constexpr bool cancelled(uint64_t x) { return ((x >> 6) & 1) != 0; }
    static constexpr uint64_t gen(uint64_t x) { return x >> 7; }
    explicit Lease(uint64_t g = 0) : state(pack(ready, 0, false, g <= max_gen ? g : max_gen)) {}
    uint64_t snapshot() const { return state.load(std::memory_order_acquire); }
    bool claim(uint64_t w, uint64_t& token) {
        token = 0;
        if (w > 15) return false;
        auto old = snapshot();
        for (;;) {
            if (phase(old) != ready || gen(old) == max_gen) return false;
            auto next = pack(running, w, false, gen(old) + 1);
            if (cas(old, next)) { token = gen(next); return true; }
        }
    }
    bool leave(uint64_t w, uint64_t token, bool finish) {
        auto old = snapshot();
        for (;;) {
            if (phase(old) != running || worker(old) != w || gen(old) != token) return false;
            auto next = pack(finish || cancelled(old) ? terminal : parked, 0, false, gen(old));
            if (cas(old, next)) return true;
        }
    }
    bool wake(uint64_t token) {
        auto old = snapshot();
        for (;;) {
            if (phase(old) != parked || gen(old) != token) return false;
            if (cas(old, pack(ready, 0, false, gen(old)))) return true;
        }
    }
    bool cancel() {
        auto old = snapshot();
        for (;;) {
            if (phase(old) == terminal || cancelled(old)) return false;
            auto next = phase(old) == running ? pack(running, worker(old), true, gen(old)) : pack(terminal, 0, false, gen(old));
            if (cas(old, next)) return true;
        }
    }
private:
    std::atomic<uint64_t> state;
    bool cas(uint64_t& old, uint64_t next) {
        return state.compare_exchange_weak(old, next, std::memory_order_acq_rel, std::memory_order_acquire);
    }
};

int main() {
    constexpr int rounds = 1000, workers = 16;
    std::vector<Lease> slots(rounds);
    std::vector<std::atomic<int>> winners(rounds);
    std::barrier gate(workers);
    std::vector<std::thread> threads;
    for (int w = 0; w < workers; ++w) threads.emplace_back([&,w]{
        for (int i = 0; i < rounds; ++i) {
            gate.arrive_and_wait();
            uint64_t token;
            if (slots[i].claim(w, token)) {
                assert(token == 1);
                winners[i].fetch_add(1, std::memory_order_relaxed);
            } else assert(token == 0);
            gate.arrive_and_wait();
        }
    });
    for (auto& t : threads) t.join();
    for (int i = 0; i < rounds; ++i) {
        assert(winners[i].load() == 1);
        auto& l = slots[i]; auto x = l.snapshot(); auto w = Lease::worker(x);
        assert(Lease::phase(x) == Lease::running);
        assert(!l.leave((w + 1) % workers, 1, false));
        assert(l.leave(w, 1, false)); assert(l.wake(1)); assert(!l.wake(1));
        uint64_t token; assert(l.claim(w, token) && token == 2);
        assert(!l.leave(w, 1, true)); assert(!l.wake(1));
        assert(l.leave(w, token, true)); assert(!l.claim(w, token));
    }
    std::vector<Lease> races(rounds);
    std::barrier race_gate(2);
    std::thread canceller([&]{for (auto& l : races) {race_gate.arrive_and_wait(); assert(l.cancel()); race_gate.arrive_and_wait();}});
    for (auto& l : races) {
        uint64_t token; assert(l.claim(0, token));
        race_gate.arrive_and_wait(); assert(l.leave(0, token, false)); race_gate.arrive_and_wait();
        assert(Lease::phase(l.snapshot()) == Lease::terminal); assert(!l.wake(token));
    }
    canceller.join();
    Lease exhausted(Lease::max_gen - 1); uint64_t token;
    assert(exhausted.claim(15, token) && token == Lease::max_gen);
    assert(exhausted.leave(15, token, false)); assert(exhausted.wake(token));
    assert(!exhausted.claim(15, token) && token == 0); assert(exhausted.cancel());
    assert(!exhausted.claim(16, token));
    std::cout << "ATOMIC_CLAIM_HOST_PASS claim_attempts=16000 contested_slots=1000 cancel_park_races=1000\n";
}
