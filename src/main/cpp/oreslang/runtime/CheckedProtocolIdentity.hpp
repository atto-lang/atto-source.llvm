#pragma once

#include <limits>
#include <type_traits>

namespace oreslang::runtime {
// Counter arithmetic only. Caller must serialize allocation and must not
// recycle the containing incarnation. Zero is reserved as unissued.
template<class UInt>
constexpr bool advance_protocol_identity(UInt& current) noexcept {
    static_assert(std::is_integral_v<UInt> && std::is_unsigned_v<UInt> &&
                  !std::is_same_v<UInt, bool>);
    if (current == std::numeric_limits<UInt>::max()) return false;
    ++current;
    return true;
}
} // namespace oreslang::runtime
