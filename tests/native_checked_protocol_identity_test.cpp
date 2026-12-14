#include "oreslang/runtime/CheckedProtocolIdentity.hpp"
#include <cassert>
#include <cstdint>
#include <limits>

using oreslang::runtime::advance_protocol_identity;

template<class UInt> void boundary() {
    UInt value = 0;
    assert(advance_protocol_identity(value) && value == 1);
    value = std::numeric_limits<UInt>::max() - 1;
    assert(advance_protocol_identity(value));
    assert(value == std::numeric_limits<UInt>::max());
    for (int i = 0; i < 8; ++i) {
        assert(!advance_protocol_identity(value));
        assert(value == std::numeric_limits<UInt>::max());
    }
}
int main() {
    boundary<std::uint8_t>();
    boundary<std::uint32_t>();
    boundary<std::uint64_t>();
    std::uint8_t value = 0;
    for (unsigned expected = 1; expected <= 255; ++expected) {
        assert(advance_protocol_identity(value));
        assert(value == expected);
    }
    assert(!advance_protocol_identity(value));
    assert(value == 255);
}
