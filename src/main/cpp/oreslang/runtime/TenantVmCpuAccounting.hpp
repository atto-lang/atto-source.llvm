#pragma once
#include <atomic>
#include <cstdint>
#include <limits>

namespace oreslang::runtime::vm::internal {
constexpr std::uint64_t cpu_ns_per_ms = 1000000;
constexpr std::uint64_t saturating_cpu_add(std::uint64_t prior, std::uint64_t elapsed) noexcept {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    return elapsed > max - prior ? max : prior + elapsed;
}
inline void charge_cpu(std::atomic<std::uint64_t>& counter, std::uint64_t elapsed) noexcept {
    auto prior = counter.load(std::memory_order_relaxed);
    while (!counter.compare_exchange_weak(prior, saturating_cpu_add(prior, elapsed),
                                          std::memory_order_relaxed, std::memory_order_relaxed)) {}
}
// Zero is the existing unlimited sentinel. Compare in ns without multiplying the budget.
constexpr bool cpu_budget_exceeded(std::uint64_t elapsed_ns, std::uint64_t budget_ms) noexcept {
    if (!budget_ms) return false;
    const auto whole_ms = elapsed_ns / cpu_ns_per_ms;
    return whole_ms > budget_ms || (whole_ms == budget_ms && elapsed_ns % cpu_ns_per_ms != 0);
}
} // namespace oreslang::runtime::vm::internal
