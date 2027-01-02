#include "atto/sharded_counter_v1.hpp"
#include <atomic>
#include <cstdlib>
#include <limits>
#include <thread>
#include <vector>

using atto::sharded_counter_v1::Counter;

static void require(bool condition) {
    if (!condition) std::abort();
}

static std::uint64_t sum(const Counter<std::uint64_t, 8>& counter) {
    std::uint64_t total = 0;
    const auto end = counter.retained_shards();
    for (std::size_t i = 0; i < end; ++i) total += counter.load_shard(i).value();
    return total;
}

static void check_segments() {
    Counter<std::uint64_t, 1> single;
    single.add(17, 9);
    require(single.load_shard(0) == 9 && !single.set_parallelism(2));

    Counter<std::uint64_t, 5> clipped;
    require(clipped.set_parallelism(5));
    clipped.add(4, 7);
    require(!clipped.set_parallelism(6) && clipped.load_shard(4) == 7);

    Counter<std::uint64_t, 4096> large;
    static_assert(sizeof(large) < 1024);
    for (std::size_t i = 0; i < 4096; ++i) {
        require(large.set_parallelism(i + 1));
        require(large.retained_shards() == i + 1 && !large.load_shard(i + 1));
        require(large.load_shard(i) == 0);
        large.add(i, i + 1);
    }
    require(large.set_parallelism(1));
    require(large.retained_shards() == 4096);
    for (std::size_t i = 0; i < 4096; ++i) require(large.load_shard(i) == i + 1);
    require(large.set_parallelism(4096));
    large.add(4095, 1);
    require(large.load_shard(4095) == 4097);
}

int main() {
    check_segments();
    Counter<std::int64_t, 2> signed_value;
    signed_value.add(0, std::numeric_limits<std::int64_t>::max());
    signed_value.add(0, 1);
    require(signed_value.load_shard(0) == std::numeric_limits<std::int64_t>::min());
    Counter<double, 2> fractions;
    require(fractions.set_parallelism(2));
    fractions.add(1, 4.25);
    fractions.add(1, -0.5);
    require(fractions.load_shard(1) == 3.75);

    Counter<std::uint64_t, 8> counter;
    require(!counter.load_shard(1) && sum(counter) == 0);
    counter.add(0, std::numeric_limits<std::uint64_t>::max());
    counter.add(0, 1);
    require(sum(counter) == 0);
    require(counter.set_parallelism(4));
    counter.add(3, 42);
    require(counter.set_parallelism(1));
    require(!counter.set_parallelism(-1) && !counter.set_parallelism(0));
    require(!counter.set_parallelism(9) && !counter.set_parallelism(1LL << 32));
    counter.add(3, 1);
    require(counter.load_shard(0) == 1 && counter.load_shard(3) == 42);
    require(counter.retained_shards() == 4 && !counter.load_shard(4));

    constexpr std::size_t writers = 8, iterations = 50000;
    constexpr auto expected = 43 + writers * iterations;
    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    for (std::size_t slot = 0; slot < writers; ++slot) {
        threads.emplace_back([&, slot] {
            while (!start.load()) std::this_thread::yield();
            for (std::size_t i = 0; i < iterations; ++i) counter.add(slot, 1);
        });
    }
    for (int width : {4, 8}) {
        threads.emplace_back([&, width] {
            while (!start.load()) std::this_thread::yield();
            for (int i = 0; i < 2000; ++i) {
                require(counter.set_parallelism(width));
                require(sum(counter) <= expected);
                require(counter.set_parallelism(1));
            }
        });
    }
    start.store(true);
    for (auto& thread : threads) thread.join();
    require(counter.retained_shards() == 8 && sum(counter) == expected);
}
