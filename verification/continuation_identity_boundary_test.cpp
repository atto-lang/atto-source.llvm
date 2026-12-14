// Native boundary checks for generation exhaustion and stale slot reuse.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
namespace {
using F = oreslang::runtime::NativeSelectContinuationFence<1>;
using A = F::AdmissionStatus;
using G = F::AdvanceStatus;
void require(bool x) { if (!x) std::abort(); }
}
int main() {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    F f(max-1), foreign(max-1);
    auto initial = f.try_register_continuation(max-1);
    require(initial.status == A::accepted);
    auto stale = initial.ticket;
    require(!foreign.try_claim(stale).valid());
    require(initial.ticket.close());
    auto replacement = f.try_register_continuation(max-1);
    require(replacement.status == A::accepted);
    require(!stale.active() && !stale.close() && !f.try_claim(stale).valid());
    require(replacement.ticket.active());
    auto lease = f.try_claim(replacement.ticket);
    require(lease.valid() && f.try_advance(max-1) == G::execution_retained);
    require(lease.close() && !lease.close());
    require(f.try_advance(max-1) == G::advanced);
    require(f.generation() == max);
    require(f.try_advance(max-1) == G::stale_generation);
    require(f.try_register_continuation(max-1).status == A::stale_generation);
    auto last = f.try_register_continuation(max);
    require(last.status == A::accepted);
    require(f.try_advance(max) == G::generation_exhausted);
    require(f.generation() == max && last.ticket.active());
    require(!f.try_claim(stale).valid());
    require(f.close() && !last.ticket.active() && f.retirement_ready());
    require(f.try_advance(max) == G::closed);
    require(f.try_register_continuation(max).status == A::closed);
    std::cout << "CONTINUATION_IDENTITY_BOUNDARY_PASS generation=max slot_reuse=pass foreign=reject retirement=once\n";
}
