#include "oreslang/runtime/ActorFrameArena.hpp"
#include <atomic>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <limits>
#include <thread>
using oreslang::runtime::ActorFrameArena;

int main() {
    unsigned lifecycles = 0, admissions = 0, retirement_races = 0;
    for (unsigned i = 0; i < 512; ++i) {
        ActorFrameArena<2, 16> a, b;
        const std::uint64_t sentinel = i + 1;
        std::uint64_t seen = 0;
        assert(a.enter(1));
        auto f = a.push(8);
        assert(f && a.write(*f, 0, &sentinel, 8));
        assert(!a.write(*f, std::numeric_limits<std::size_t>::max(), &sentinel, 8));
        assert(!a.read(*f, 7, &seen, 2));
        assert(a.read(*f, 8, nullptr, 0));
        assert(!a.read(*f, 0, nullptr, 1));
        assert(!b.enter(1));
        assert(a.suspend());
        assert(!a.enter(2));
        assert(b.enter(1));
        auto g = b.push(8);
        assert(g && !b.read(*f, 0, &seen, 8) && !b.pop(*f) && !b.poisoned());
        assert(b.pop(*g) && b.finish());
        std::thread carrier([&] {
            assert(a.enter(1));
            assert(a.read(*f, 0, &seen, 8) && seen == sentinel);
            assert(a.pop(*f) && a.finish());
        });
        carrier.join();
        assert(a.enter(1)); // repeated execution ID, different frame sequence
        auto replacement = a.push(8);
        assert(replacement && !a.read(*f, 0, &seen, 8));
        assert(a.read(*replacement, 0, &seen, 8) && seen == 0);
        assert(a.pop(*replacement) && a.finish());
        assert(a.retire_quiesced() && a.retire_quiesced() && !a.enter(1));
        ++lifecycles;
    }
    for (unsigned i = 0; i < 128; ++i) {
        ActorFrameArena<1, 8> a;
        std::atomic<unsigned> ready{0}, done{0}, winners{0};
        auto contend = [&] {
            ready.fetch_add(1);
            while (ready.load() != 2) std::this_thread::yield();
            bool won = a.enter(1);
            if (won) winners.fetch_add(1);
            done.fetch_add(1);
            while (done.load() != 2) std::this_thread::yield();
            if (won) assert(a.finish());
        };
        std::thread first(contend), second(contend);
        first.join(); second.join();
        assert(winners.load() == 1 && a.retire_quiesced());
        ++admissions;
    }
    for (unsigned i = 0; i < 128; ++i) {
        ActorFrameArena<1, 8> a;
        std::atomic<unsigned> ready{0}, done{0};
        bool entered = false, retired = false;
        std::thread first([&] {
            ready.fetch_add(1);
            while (ready.load() != 2) std::this_thread::yield();
            entered = a.enter(1);
            done.fetch_add(1);
            while (done.load() != 2) std::this_thread::yield();
            if (entered) assert(a.finish());
        });
        std::thread second([&] {
            ready.fetch_add(1);
            while (ready.load() != 2) std::this_thread::yield();
            retired = a.retire_quiesced();
            done.fetch_add(1);
        });
        first.join(); second.join();
        assert(entered != retired);
        assert(a.retire_quiesced() && !a.enter(1));
        ++retirement_races;
    }
    std::cout << "lifecycles=" << lifecycles << " admission_races=" << admissions
              << " retirement_races=" << retirement_races << '\n';
}
