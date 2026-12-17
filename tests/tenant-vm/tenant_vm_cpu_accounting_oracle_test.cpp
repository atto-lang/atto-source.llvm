#include "TenantVmCpuAccounting.hpp"
#include <array>
#include <cassert>
#include <iostream>
#include <random>
#include <thread>
using namespace oreslang::runtime::vm::internal;

int main() {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    std::mt19937_64 rng(20261212);
    auto check = [&](std::uint64_t a, std::uint64_t b) {
        // Independent oracle: unsigned wrap detection, and guarded multiplication.
        const auto sum = a + b;
        assert(saturating_cpu_add(a, b) == (sum < a ? max : sum));
        const bool over = b != 0 && b <= max / cpu_ns_per_ms && a > b * cpu_ns_per_ms;
        assert(cpu_budget_exceeded(a, b) == over);
    };
    for (unsigned i = 0; i < 100000; ++i) {
        const auto a = rng(), b = rng();
        check(a, b);
        check(a, b % (max / cpu_ns_per_ms + 2));
    }
    constexpr std::size_t workers = 8, turns = 10000;
    std::array<std::array<std::uint64_t, turns>, workers> deltas{};
    std::uint64_t expected = 0;
    for (auto& batch : deltas) for (auto& delta : batch) {
        delta = rng() % 1000000;
        expected += delta;
    }
    std::atomic<std::uint64_t> counter{0};
    auto run = [&] {
        std::array<std::thread, workers> threads;
        for (std::size_t i = 0; i < workers; ++i)
            threads[i] = std::thread([&, i] { for (auto delta : deltas[i]) charge_cpu(counter, delta); });
        for (auto& t : threads) t.join();
    };
    run();
    assert(counter.load() == expected);
    counter.store(max - expected);
    run();
    assert(counter.load() == max);
    counter.store(max - expected / 2);
    run();
    assert(counter.load() == max);
    std::cout << "PASS: 400000 arithmetic oracle comparisons; 240000 variable concurrent charges\n";
}
