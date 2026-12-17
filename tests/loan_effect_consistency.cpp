#include "oreslang/types/CriticalHandleStateContract.hpp"
#include <cstdint>
#include <iostream>
#include <stdexcept>
using namespace oreslang;
static void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
int main() {
    std::uint64_t checks = 0;
    // Independent reviewed v1 mask: Suspend=4, Io=8, Block=32, Ffi=64.
    // A read-only loan additionally forbids StateWrite=2.
    for (std::uint32_t row = 0; row < 1024; ++row) {
        for (bool read_only : {false, true}) {
            const FunctionEffects effects{row};
            const bool expected = (row & (108u | (read_only ? 2u : 0u))) == 0;
            require(effects.admissible_with_state_loan(read_only) == expected,
                    "state loan effect mismatch");
            ++checks;
            CriticalStateCallback callback{};
            callback.callback_critical = !read_only;
            callback.one_state_parameter = true;
            callback.inferred = effects;
            require((admit_critical_handle_state(callback, FunctionEffects{1023}) ==
                     CriticalStateAdmission::Accept) == expected,
                    "protected callback effect mismatch");
            ++checks;
        }
    }
    for (std::uint32_t invalid : {1024u, 1u << 31, 0xffffffffu}) {
        for (bool read_only : {false, true}) {
            require(!FunctionEffects{invalid}.admissible_with_state_loan(read_only),
                    "invalid row must fail closed");
            ++checks;
        }
    }
    std::cout << "HOST_ONLY checks=" << checks << '\n';
}
