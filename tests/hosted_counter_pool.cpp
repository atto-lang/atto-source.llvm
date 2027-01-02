#include "oreslang/runtime/HostedCounter.hpp"
#include <array>
#include <atomic>
#include <cstdlib>
#include <thread>

using namespace atto::hosted;

static void require(bool ok) {
    if (!ok) std::abort();
}

struct Probe {
    IntCounter* count;
    FloatCounter* weight;
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    unsigned visits = 0;
};

static void record(void* capture) {
    // A new thread (even with a recycled thread ID) starts at zero.
    thread_local unsigned visits = 0;
    auto& probe = *static_cast<Probe*>(capture);
    probe.visits = ++visits;
    atto_counter_add_i64(probe.count, 1);
    atto_counter_add_f64(probe.weight, 0.5);
}

static void hold(void* capture) {
    auto& probe = *static_cast<Probe*>(capture);
    record(capture);
    probe.started.store(true);
    while (!probe.release.load()) std::this_thread::yield();
    record(capture);
}

static void write(void* capture) {
    auto& probe = *static_cast<Probe*>(capture);
    probe.started.store(true);
    do {
        atto_counter_add_i64(probe.count, 1);
        atto_counter_add_f64(probe.weight, 0.5);
        ++probe.visits;
    } while (!probe.release.load());
}

int main() {
    require(atto_counter_set_worker_count(1));
    require(!atto_counter_set_worker_count(0) && !atto_counter_set_worker_count(33));
    auto* count = atto_counter_automatic_i64();
    auto* weight = atto_counter_automatic_f64();
    require(atto_counter_retained_shards_i64(count) == 2);
    Probe probe{count, weight};
    atto_counter_join(atto_counter_spawn(record, &probe, 1));
    atto_counter_join(atto_counter_spawn(record, &probe, 2));
    require(probe.visits == 2 && atto_counter_load_shard_i64(count, 1) == 2);

    require(atto_counter_set_worker_count(4));
    auto* running = atto_counter_spawn(hold, &probe, 4);
    while (!probe.started.load()) std::this_thread::yield();
    auto* queued = atto_counter_spawn(record, &probe, 4);
    require(atto_counter_set_worker_count(1));
    probe.release.store(true);
    atto_counter_join(queued);
    atto_counter_join(running);
    require(probe.visits == 3);
    require(atto_counter_retained_shards_i64(count) == 5);
    require(atto_counter_load_shard_i64(count, 4) == 1);
    require(atto_counter_load_shard_i64(count, 0) == 2);
    require(atto_counter_load_shard_f64(weight, 4) == 0.5);

    // Explicit width sticks even as the retired worker is reactivated.
    atto_counter_set_parallelism_i64(count, 1);
    require(atto_counter_set_worker_count(8));
    atto_counter_join(atto_counter_spawn(record, &probe, 4));
    require(probe.visits == 4);
    require(atto_counter_retained_shards_i64(count) == 5);
    require(atto_counter_load_shard_i64(count, 0) == 3);
    require(atto_counter_retained_shards_f64(weight) == 9);
    require(atto_counter_load_shard_f64(weight, 4) == 1);
    atto_counter_drop_i64(count);
    atto_counter_drop_f64(weight);

    // Compare to independent per-worker counts while resizing both types.
    count = atto_counter_automatic_i64();
    weight = atto_counter_automatic_f64();
    std::array<Probe, 8> writers{};
    std::array<CounterTask*, 8> tasks{};
    for (unsigned i = 0; i < writers.size(); ++i) {
        writers[i].count = count;
        writers[i].weight = weight;
        tasks[i] = atto_counter_spawn(write, &writers[i], i + 1);
    }
    for (auto& writer : writers) while (!writer.started.load()) std::this_thread::yield();
    for (int i = 0; i < 2000; ++i) {
        require(atto_counter_set_worker_count(i % 32 + 1));
        require(atto_counter_load_shard_i64(count, 0) >= 0);
    }
    for (auto& writer : writers) writer.release.store(true);
    for (auto* task : tasks) atto_counter_join(task);
    std::int64_t expected = 0;
    for (auto& writer : writers) expected += writer.visits;
    require(expected >= 8 && atto_counter_retained_shards_i64(count) == 33);
    require(atto_counter_retained_shards_f64(weight) == 33);
    std::int64_t actual = 0;
    double sum = 0;
    for (int i = 0; i < 33; ++i) {
        actual += atto_counter_load_shard_i64(count, i);
        sum += atto_counter_load_shard_f64(weight, i);
    }
    require(actual == expected && sum == expected * 0.5);
    atto_counter_drop_i64(count);
    atto_counter_drop_f64(weight);
    require(atto_counter_set_worker_count(1));

    // Both captures borrow the same handles. Joining the fast task must
    // leave the slow writer and its retired shard alive until its last use.
    count = atto_counter_automatic_i64();
    weight = atto_counter_automatic_f64();
    Probe slow{count, weight}, fast{count, weight};
    require(atto_counter_set_worker_count(2));
    auto* pending = atto_counter_spawn(hold, &slow, 2);
    while (!slow.started.load()) std::this_thread::yield();
    atto_counter_join(atto_counter_spawn(record, &fast, 1));
    require(atto_counter_load_shard_i64(count, 1) == 1);
    require(atto_counter_load_shard_i64(count, 2) == 1);
    require(atto_counter_set_worker_count(1));
    slow.release.store(true);
    atto_counter_join(pending);
    require(atto_counter_retained_shards_i64(count) == 3);
    require(atto_counter_retained_shards_f64(weight) == 3);
    for (int slot = 0; slot < 3; ++slot) {
        require(atto_counter_load_shard_i64(count, slot) == 1);
        require(atto_counter_load_shard_f64(weight, slot) == 0.5);
    }
    atto_counter_drop_i64(count);
    atto_counter_drop_f64(weight);
}
