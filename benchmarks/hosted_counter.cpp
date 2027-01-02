// Write-heavy host comparison. See docs/SHARDED_COUNTER.md for the different
// semantics of relaxed atomics, snapshot publication and approximate reads.
#include "oreslang/runtime/HostedCounter.hpp"
#include "oreslang/runtime/LeftRightSnapshotV1.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace {
using Snapshot = oreslang::LeftRightSnapshotV1<std::int64_t, 1>;
constexpr int updates = 250000;
constexpr int trials = 5;

void check(bool ok) {
    if (!ok) std::abort();
}

struct Work {
    alignas(128) std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    alignas(128) std::atomic<std::int64_t> plain{0};
    alignas(128) std::mutex mutex;
    std::int64_t value = 0;
    Snapshot snapshot{0};
    atto::hosted::IntCounter* counter = atto_counter_automatic_i64();

    ~Work() { atto_counter_drop_i64(counter); }
};

enum Mode { atomic, locked, publication, automatic, modes };

template<Mode mode>
void write(void* capture) {
    auto& w = *static_cast<Work*>(capture);
    ++w.ready;
    while (!w.start.load()) std::this_thread::yield();
    for (int i = 0; i < updates; ++i) {
        if constexpr (mode == atomic) {
            w.plain.fetch_add(1, std::memory_order_relaxed);
        } else if constexpr (mode == automatic) {
            atto_counter_add_i64(w.counter, 1);
        } else {
            // LeftRightSnapshotV1 publishes complete replacements. Serialize
            // increments and finish replica repair before releasing the writer.
            std::lock_guard lock(w.mutex);
            ++w.value;
            if constexpr (mode == publication) {
                check(w.snapshot.try_publish(w.value) == Snapshot::Publish::published);
                check(w.snapshot.try_step() == Snapshot::Step::repaired);
            }
        }
    }
}

double measure(unsigned workers, unsigned mode) {
    using Clock = std::chrono::steady_clock;
    constexpr std::array<void (*)(void*), modes> run{
        write<atomic>, write<locked>, write<publication>, write<automatic>};
    Work w;
    std::array<atto::hosted::CounterTask*, 8> tasks{};
    for (unsigned i = 0; i < workers; ++i)
        tasks[i] = atto_counter_spawn(run[mode], &w, i + 1);
    while (w.ready.load() != workers) std::this_thread::yield();
    const auto start = Clock::now();
    w.start.store(true);
    for (unsigned i = 0; i < workers; ++i) atto_counter_join(tasks[i]);
    const std::chrono::duration<double> elapsed = Clock::now() - start;
    const std::int64_t expected = workers * updates;
    if (mode == atomic) check(w.plain.load() == expected);
    if (mode == locked) check(w.value == expected);
    if (mode == publication) check(w.snapshot.try_read(0) == expected);
    if (mode == automatic) {
        std::int64_t sum = 0;
        const auto end = atto_counter_retained_shards_i64(w.counter);
        for (std::int64_t i = 0; i < end; ++i) sum += atto_counter_load_shard_i64(w.counter, i);
        check(sum == expected);
    }
    return expected / elapsed.count() / 1e6;
}
} // namespace

int main() {
    std::puts("workers atomic mutex mutex+LeftRight automatic (median million updates/s)");
    for (unsigned workers : {1, 2, 4, 8}) {
        check(atto_counter_set_worker_count(workers));
        std::array<std::array<double, trials>, modes> results{};
        for (unsigned mode = 0; mode < modes; ++mode) measure(workers, mode);
        for (int trial = 0; trial < trials; ++trial) {
            for (unsigned index = 0; index < modes; ++index) {
                const auto mode = (trial + index) % modes;
                results[mode][trial] = measure(workers, mode);
            }
        }
        std::printf("%u", workers);
        for (auto& samples : results) {
            std::sort(samples.begin(), samples.end());
            std::printf(" %.2f", samples[trials / 2]);
        }
        std::puts("");
    }
}
