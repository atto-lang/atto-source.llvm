#pragma once
#include "CarrierTopologyPlan.hpp"
#include <array>
#include <cstddef>
#include <cstdint>

namespace oreslang::numa {
// Single-owner state: one cursor per soft carrier, never shared concurrently.
// A batch is advisory, not an execution lease or a placement permission.
class ProbeCursor {
    std::size_t local_=0, global_=0;
    unsigned phase_=0;
public:
    static constexpr std::size_t max_probes=63;
    struct Batch {
        std::array<std::size_t,max_probes> lanes{};
        std::size_t count=0;
        bool global=false;
    };
    // The caller supplies the current immutable plan and active lane span.
    // A mismatch, strict binding, invalid home or zero budget does not advance.
    // Fairness is conditional on repeated calls with a stable eligible span.
    Batch next(const Plan& p,std::size_t home,std::size_t span,
               bool soft,std::size_t budget=max_probes) noexcept {
        Batch b;
        if (!soft || span<2 || span>Plan::max_lanes || home>=span ||
            budget==0 || !p.global_victim(home,span-2,0) ||
            p.global_victim(home,span-1,0)) return b;
        const auto peers=span-1;
        b.global=phase_==3;
        auto& cursor=b.global?global_:local_;
        cursor%=peers;
        const auto rotation=static_cast<std::int32_t>(cursor);
        const auto limit=budget<max_probes?budget:max_probes;
        for (std::size_t rank=0;rank<peers && rank<limit;++rank) {
            auto v=b.global?p.global_victim(home,rank,rotation)
                           :p.victim(home,rank,rotation);
            if (!v) return Batch{};
            b.lanes[b.count++]=*v;
        }
        cursor=(cursor+1)%peers;
        phase_=(phase_+1)%4;
        return b;
    }
};
} // namespace oreslang::numa
