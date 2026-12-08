#pragma once
#include <cstdint>
#include <limits>
#include <optional>
namespace oreslang::runtime {
struct SlabMemoryPressureV1 final {
    std::uint64_t live_block_bytes;
    std::uint64_t committed_bytes;
    std::uint64_t budget_bytes;
    std::uint64_t reserved_bytes;
    std::uint64_t live_objects;
};
// Single-owner scalar snapshot. No physical RSS or whole-actor attribution.
inline std::optional<SlabMemoryPressureV1> checked_slab_memory_pressure_v1(
        bool retired, std::uint64_t live, std::uint64_t committed,
        std::uint64_t budget, std::uint64_t reserved, std::uint64_t objects) noexcept {
    constexpr auto max = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (retired || live > committed || committed > budget || budget > reserved || reserved > max
            || (live == 0) != (objects == 0) || objects > live) return std::nullopt;
    return SlabMemoryPressureV1{live, committed, budget, reserved, objects};
}
}
