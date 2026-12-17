#pragma once
#include <cstddef>

namespace oreslang::runtime::detail {

// Checked half-open interval. On denial the output is unchanged.
// Empty ranges are valid at the end of the requested payload.
inline constexpr bool owned_slab_range_end(std::size_t extent,
        std::size_t offset, std::size_t count, std::size_t& end) noexcept {
    if (offset > extent || count > extent - offset) return false;
    end = offset + count;
    return true;
}

} // namespace oreslang::runtime::detail
