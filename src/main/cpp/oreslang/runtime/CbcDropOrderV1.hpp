#pragma once
#include <array>
#include <cstdint>
#include <cstddef>
#include <optional>
namespace atto_cbc_v1 {
// Edge u->v: u needs v alive until u is destroyed. Fixed-size logical plan.
// Caller must keep graph and live mask stable during execution; no allocation.
template<std::size_t N> struct DropGraph {
    static_assert(N>0 && N<=64);
    using Mask=std::uint64_t;
    static constexpr Mask domain=~Mask{0}>>(64-N);
    std::array<Mask,N> needs{};
    struct Plan { std::array<unsigned,N> order{}; std::size_t count=0; };
    [[nodiscard]] std::optional<Plan> plan(Mask live) const noexcept {
        if(live&~domain)return std::nullopt;
        for(unsigned u=0;u<N;++u){
            if(needs[u]&~domain)return std::nullopt;
            if((live&(Mask{1}<<u))&&(needs[u]&~live))return std::nullopt;
        }
        Plan out;
        // Validate the whole live induced graph before caller performs any drops.
        while(live){
            Mask blocked=0;
            for(unsigned u=0;u<N;++u)if(live&(Mask{1}<<u))blocked|=needs[u];
            Mask ready=live&~blocked;
            if(!ready)return std::nullopt;
            // Stable tie-break: highest slot first, independent of edge iteration order.
            unsigned chosen=0;
            for(unsigned u=0;u<N;++u)if(ready&(Mask{1}<<u))chosen=u;
            out.order[out.count++]=chosen;
            live&=~(Mask{1}<<chosen);
        }
        return out;
    }
};
}
