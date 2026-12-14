#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace oreslang::numa {
// Advisory metadata only; never a CPU/memory permission or placement proof.
struct Location {
    int cpu=-1, package=-1, core=-1, l2=-1, llc=-1, numa=-1;
    bool valid() const noexcept {
        if (cpu < -1 || package < -1 || core < -1 || l2 < -1 || llc < -1 || numa < -1) return false;
        if (cpu < 0 && (package >= 0 || core >= 0 || l2 >= 0 || llc >= 0 || numa >= 0)) return false;
        return package >= 0 || (core < 0 && l2 < 0 && llc < 0);
    }
};
inline std::optional<std::size_t> tier(Location a, Location b) noexcept {
    if (!a.valid() || !b.valid()) return std::nullopt;
    const bool pkg=a.package>=0 && a.package==b.package;
    if (pkg && a.core>=0 && a.core==b.core) return 0;
    if (pkg && a.l2>=0 && a.l2==b.l2) return 1;
    if (pkg && a.llc>=0 && a.llc==b.llc) return 2;
    if (a.numa>=0 && a.numa==b.numa) return 3;
    return 4;
}
class Plan {
    using Row=std::array<std::vector<std::size_t>,5>;
    std::vector<Row> peers_;
    explicit Plan(std::size_t n):peers_(n){}
    static std::size_t wrap(std::int32_t r,std::size_t k,std::size_t n) noexcept {
        const auto d=static_cast<std::int64_t>(n);
        auto x=(static_cast<std::int64_t>(r)+static_cast<std::int64_t>(k))%d;
        return static_cast<std::size_t>(x<0?x+d:x);
    }
public:
    static constexpr std::size_t max_lanes=512;
    // Allocation is confined to construction. Caller must handle bad_alloc.
    static std::optional<Plan> build(const std::vector<Location>& locations) {
        if (locations.empty() || locations.size()>max_lanes) return std::nullopt;
        for (const auto& l:locations) if (!l.valid()) return std::nullopt;
        Plan p(locations.size());
        for (std::size_t i=0;i<locations.size();++i)
            for (std::size_t j=0;j<locations.size();++j)
                if (i!=j) p.peers_[i][*tier(locations[i],locations[j])].push_back(j);
        return p;
    }
    std::optional<std::size_t> victim(std::size_t thief,std::size_t rank,std::int32_t rotation) const noexcept {
        if (thief>=peers_.size() || rank>=peers_.size()-1) return std::nullopt;
        for (const auto& group:peers_[thief]) {
            if (rank<group.size()) return group[wrap(rotation,rank,group.size())];
            rank-=group.size();
        }
        return std::nullopt;
    }
    std::optional<std::size_t> global_victim(std::size_t thief,std::size_t rank,std::int32_t rotation) const noexcept {
        if (thief>=peers_.size() || rank>=peers_.size()-1) return std::nullopt;
        const auto k=wrap(rotation,rank,peers_.size()-1);
        return k>=thief?k+1:k;
    }
};
} // namespace oreslang::numa
