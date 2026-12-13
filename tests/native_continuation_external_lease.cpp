// Directed actual API checks for external physical execution leases.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <cstdlib>
#include <iostream>
#include <limits>
#include <utility>
using F = oreslang::runtime::NativeSelectContinuationFence<2>;
static void require(bool yes) { if (!yes) std::abort(); }
int main() {
    F f;
    require(!f.try_retain_external(0).valid());
    auto t = f.register_continuation(1);
    auto a = f.try_retain_external(1);
    require(a.valid() && a.generation() == 1 && f.executing() == 1);
    require(!f.try_retain_external(1).valid());
    require(f.try_register_continuation(1).status == F::AdmissionStatus::capacity_exhausted);
    auto b = f.try_claim(t);
    require(b.valid() && f.executing() == 2 && f.pending_tickets() == 0);
    require(!f.try_claim(t).valid() && !f.advance(1));
    require(a.close() && !a.close() && f.executing() == 1);
    auto c = f.try_retain_external(1);
    require(c.valid() && f.executing() == 2 && f.close());
    require(!f.retirement_ready() && !f.try_retain_external(1).valid());
    require(b.close() && !f.retirement_ready());
    auto moved = std::move(c);
    require(!c.valid() && moved.valid() && moved.close());
    require(f.retirement_ready() && !moved.close());
    F generation;
    auto lease = generation.try_retain_external(1);
    require(lease.valid() && !generation.advance(1));
    require(lease.close() && generation.advance(1));
    require(!generation.try_retain_external(1).valid());
    auto fresh = generation.try_retain_external(2);
    require(fresh.valid() && fresh.close());
    F limit(std::numeric_limits<std::uint64_t>::max());
    auto max = limit.try_retain_external(std::numeric_limits<std::uint64_t>::max());
    require(max.valid() && max.close());
    require(limit.try_advance(std::numeric_limits<std::uint64_t>::max()) == F::AdvanceStatus::generation_exhausted);
    F::Execution orphan;
    {
        F owner;
        orphan = owner.try_retain_external(1);
        require(orphan.valid());
    }
    require(orphan.valid() && orphan.close() && !orphan.close());
    std::cout << "EXTERNAL_LEASE_DIRECTED_PASS cases=5\n";
}
