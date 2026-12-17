// Exhaustive host-only admission check. No guest compiler or scheduler proof.
#include "oreslang/types/CriticalHandleStateContract.hpp"
#include <cstdint>
#include <iostream>
#include <stdexcept>
using namespace oreslang;
int main() {
    std::uint64_t checks = 0, accepted = 0;
    // Independent oracle for the 10 defined effect bits; do not call permits().
    for (unsigned inferred = 0; inferred < 1024; ++inferred)
        for (unsigned bound = 0; bound < 1024; ++bound)
            for (unsigned flags = 0; flags < 8; ++flags) {
                CriticalStateCallback c{};
                c.one_state_parameter = true;
                c.inferred = {inferred};
                c.callback_critical = (flags & 1u) != 0;
                c.state_loan_live_across_suspend = (flags & 2u) != 0;
                c.continuation_generation_fenced = (flags & 4u) != 0;
                const bool expect = (inferred & ~bound) == 0 &&
                    (inferred & 108u) == 0 && // suspend, io, block, ffi
                    ((inferred & 2u) == 0 || c.callback_critical) &&
                    !c.state_loan_live_across_suspend;
                for (bool serial : {false, true}) {
                    const bool actual = admit_critical_handle_state(c, {bound}, serial)
                        == CriticalStateAdmission::Accept;
                    if (actual != expect) throw std::runtime_error("effect-row admission mismatch");
                    ++checks;
                    accepted += actual;
                }
            }
    if (checks != 16777216u || accepted != 77760u)
        throw std::runtime_error("unexpected exhaustive census");
    std::cout << "HOST_ONLY checks=" << checks << " accepted=" << accepted << '\n';
}
