// Mixed host operations on four or eight concurrent workers. Each mode uses
// the same deterministic read schedule and validates every observed total.
#include "atto/sharded_counter_v1.hpp"
#include "oreslang/runtime/LeftRightSnapshotV1.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <random>
#include <thread>

namespace {
constexpr unsigned operations = 500000;
constexpr unsigned schedule_size = 10000;
constexpr unsigned trials = 5;
static_assert(operations % schedule_size == 0 && schedule_size % 100 == 0);
using Word = std::int64_t;

void check(bool ok) {
    if (!ok) std::abort();
}

struct Atomic {
    std::atomic<Word> count{0};
    void add(unsigned) { count.fetch_add(1, std::memory_order_relaxed); }
    Word read(unsigned) { return count.load(std::memory_order_relaxed); }
};

template<unsigned N> struct Shards {
    atto::sharded_counter_v1::Counter<Word, 4096> count;
    Shards() { check(count.set_parallelism(N)); }
    void add(unsigned slot) { count.add(slot, 1); }
    Word read(unsigned) {
        const auto end = count.retained_shards();
        Word sum = 0;
        for (std::size_t i = 0; i < end; ++i) sum += count.load_shard(i).value();
        return sum;
    }
};

template<unsigned N> struct Publication {
    using Snapshot = oreslang::LeftRightSnapshotV1<Word, N>;
    std::mutex writers;
    Word total = 0;
    Snapshot snapshot{0};
    void add(unsigned) {
        // Each writer publishes a complete replacement. Finish repair before
        // the next increment so no write can be lost or counted twice.
        std::lock_guard lock(writers);
        check(snapshot.try_publish(++total) == Snapshot::Publish::published);
        while (true) {
            const auto step = snapshot.try_step();
            if (step == Snapshot::Step::repaired) return;
            check(step == Snapshot::Step::waiting);
            std::this_thread::yield();
        }
    }
    Word read(unsigned slot) { return snapshot.try_read(slot).value(); }
};

template<unsigned N, class Counter>
double measure(unsigned reads) {
    using Clock = std::chrono::steady_clock;
    const Word expected = N * (operations / 100) * (100 - reads);
    alignas(128) Counter counter;
    alignas(128) std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    std::array<std::thread, N> workers;
    for (unsigned slot = 0; slot < N; ++slot) {
        workers[slot] = std::thread([&, slot] {
            // Each worker gets its own reproducible ordering, shared across
            // modes. Keep the shuffle and thread startup outside the timer.
            std::array<bool, schedule_size> schedule{};
            std::fill_n(schedule.begin(), schedule_size / 100 * reads, true);
            std::shuffle(schedule.begin(), schedule.end(), std::mt19937(42 + slot));
            Word previous = 0;
            ++ready;
            while (!start.load()) std::this_thread::yield();
            for (unsigned i = 0; i < operations; ++i) {
                if (schedule[i % schedule_size]) {
                    const auto value = counter.read(slot);
                    // Increment-only reads are monotone even when the scan
                    // spans several instants. No linearizable snapshot assumed.
                    check(value >= previous && value <= expected);
                    previous = value;
                } else {
                    counter.add(slot);
                }
            }
        });
    }
    while (ready.load() != N) std::this_thread::yield();
    const auto before = Clock::now();
    start.store(true);
    for (auto& worker : workers) worker.join();
    const std::chrono::duration<double> elapsed = Clock::now() - before;
    check(counter.read(0) == expected);
    return N * operations / elapsed.count() / 1e6;
}

template<unsigned N>
void sweep() {
    constexpr std::array<double (*)(unsigned), 3> modes{
        measure<N, Atomic>, measure<N, Shards<N>>, measure<N, Publication<N>>};
    for (unsigned reads : {0, 1, 5, 10, 25, 50, 75, 80, 85, 90, 95, 97, 98, 99, 100}) {
        for (auto run : modes) run(reads);
        std::array<std::array<double, trials>, modes.size()> samples{};
        for (unsigned trial = 0; trial < trials; ++trial) {
            for (unsigned index = 0; index < modes.size(); ++index) {
                const auto mode = (index + trial) % modes.size();
                samples[mode][trial] = modes[mode](reads);
            }
        }
        std::printf("%u,%u", N, reads);
        for (auto& row : samples) {
            std::sort(row.begin(), row.end());
            std::printf(",%.2f", row[trials / 2]);
        }
        std::puts("");
        std::fflush(stdout);
    }
}
} // namespace

int main() {
    std::puts("workers,read_percent,atomic_Mops,sharded_Mops,left_right_Mops");
    sweep<4>();
    sweep<8>();
}
