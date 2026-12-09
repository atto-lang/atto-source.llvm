// Host-only fixed-capacity queue substrate; serialized by one mutex.
#include <array>
#include <barrier>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <thread>

class Queue {
    enum Phase { idle, ready, running };
    struct Actor { uint64_t gen = 0; Phase phase = idle; unsigned lane = 0; };
    static constexpr unsigned lanes = 4, actors = 8, capacity = 2;
    std::array<Actor, actors> a{};
    std::array<unsigned, lanes> used{};
    std::mutex lock;
    static unsigned domain(unsigned lane) { return lane / 2; }
public:
    uint64_t enqueue(unsigned id, unsigned lane) {
        std::lock_guard guard(lock);
        if (id >= actors || lane >= lanes) return 0;
        auto& x = a[id];
        if (x.phase != idle || x.gen == UINT64_MAX || used[lane] == capacity) return 0;
        ++used[lane]; x.phase = ready; x.lane = lane; return ++x.gen;
    }
    bool transfer(unsigned id, uint64_t gen, unsigned from, unsigned to) {
        std::lock_guard guard(lock);
        if (id >= actors || from >= lanes || to >= lanes || from == to || domain(from) != domain(to)) return false;
        auto& x = a[id];
        if (x.phase != ready || x.gen != gen || x.lane != from || used[to] == capacity) return false;
        --used[from]; ++used[to]; x.lane = to; return true;
    }
    bool claim(unsigned id, uint64_t gen, unsigned lane) {
        std::lock_guard guard(lock);
        if (id >= actors || lane >= lanes) return false;
        auto& x = a[id];
        if (x.phase != ready || x.gen != gen || x.lane != lane) return false;
        --used[lane]; x.phase = running; return true;
    }
    bool finish(unsigned id, uint64_t gen, unsigned lane) {
        std::lock_guard guard(lock);
        if (id >= actors || lane >= lanes) return false;
        auto& x = a[id];
        if (x.phase != running || x.gen != gen || x.lane != lane) return false;
        x.phase = idle; return true;
    }
    bool cancel(unsigned id, uint64_t gen) {
        std::lock_guard guard(lock);
        if (id >= actors) return false;
        auto& x = a[id];
        if (x.phase != ready || x.gen != gen) return false;
        --used[x.lane]; x.phase = idle; return true;
    }
    bool invariant() {
        std::lock_guard guard(lock);
        std::array<unsigned, lanes> actual{};
        for (const auto& x : a) if (x.phase == ready) ++actual[x.lane];
        for (auto n : actual) if (n > capacity) return false;
        return actual == used;
    }
};

int main() {
    Queue q;
    auto g = q.enqueue(0, 0);
    assert(g == 1 && !q.enqueue(0, 1));
    assert(q.enqueue(1, 1) && q.enqueue(2, 1));
    assert(!q.transfer(0, g, 0, 1) && !q.transfer(0, g, 0, 2));
    assert(q.cancel(1, 1) && q.transfer(0, g, 0, 1));
    assert(!q.claim(0, g, 0) && q.claim(0, g, 1));
    assert(!q.cancel(0, g) && !q.finish(0, g, 0) && q.finish(0, g, 1));
    assert(q.enqueue(0, 0) == 2 && !q.cancel(0, g) && q.cancel(0, 2));
    assert(q.invariant());
    constexpr unsigned rounds = 2000;
    std::array<Queue, rounds> slots;
    std::array<bool, rounds> moved{}, claimed{};
    std::barrier gate(3);
    std::thread thief([&]{for (unsigned i=0;i<rounds;++i) {gate.arrive_and_wait(); moved[i]=slots[i].transfer(0,1,0,1); gate.arrive_and_wait();}});
    std::thread worker([&]{for (unsigned i=0;i<rounds;++i) {gate.arrive_and_wait(); claimed[i]=slots[i].claim(0,1,0); gate.arrive_and_wait();}});
    for (unsigned i=0;i<rounds;++i) {
        auto& s=slots[i]; assert(s.enqueue(0,0)==1);
        gate.arrive_and_wait(); gate.arrive_and_wait();
        assert(moved[i]!=claimed[i]);
        if (moved[i]) assert(s.claim(0,1,1));
        assert(s.finish(0,1,moved[i]?1:0));
        assert(!s.claim(0,1,0) && !s.claim(0,1,1) && s.invariant());
    }
    thief.join(); worker.join();
    std::cout << "LANE_QUEUE_HOST_PASS races=2000\n";
}
