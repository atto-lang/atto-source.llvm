#pragma once
#include <cstdint>
#include <optional>
namespace atto::parallel_partition {
struct Range { std::uint64_t begin, end; };
// The worker count is explicitly limited to u32. For index <= workers,
// q*index <= rows and r*index < 2^64, so no intermediate can wrap.
[[nodiscard]] inline std::optional<Range> split(std::uint64_t rows,
        std::uint32_t workers, std::uint32_t worker) noexcept {
    if (workers == 0 || worker >= workers) return std::nullopt;
    const std::uint64_t q = rows / workers, r = rows % workers;
    const auto boundary = [&](std::uint64_t i) { return q*i + (r*i)/workers; };
    return Range{boundary(worker), boundary(std::uint64_t(worker)+1)};
}
}
