#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace oreslang::runtime::vm {
// Saturate rather than allowing a large backoff to wrap to an earlier time.
constexpr std::uint64_t restart_backoff_deadline_ns(std::uint64_t now, std::uint32_t base_ms,
                                                    std::size_t failure_count) noexcept {
    const std::size_t exponent = std::min<std::size_t>(failure_count ? failure_count - 1 : 0, 16);
    const std::uint64_t factor = std::uint64_t{1000000} << exponent;
    const std::uint64_t remaining = std::numeric_limits<std::uint64_t>::max() - now;
    return base_ms > remaining / factor ? std::numeric_limits<std::uint64_t>::max()
                                        : now + std::uint64_t{base_ms} * factor;
}
static_assert(restart_backoff_deadline_ns(100, 10, 1) == 10000100);
static_assert(restart_backoff_deadline_ns(100, 10, 2) == 20000100);
static_assert(restart_backoff_deadline_ns(std::numeric_limits<std::uint64_t>::max() - 1,
                                         300000, 17) == std::numeric_limits<std::uint64_t>::max());
} // namespace oreslang::runtime::vm
