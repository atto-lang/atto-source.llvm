#pragma once
#include "CoverageProbePlanV1.hpp"

namespace oreslang::coverage_v1 {
// One independently observed, retained counter-update instruction. Repeated
// updates of one site are allowed (e.g. cloned CFG paths); coverage of each
// dynamic path and absence of double counting need separate semantic tests.
struct RetainedProbe {
    std::uint32_t ordinal;
    Site site;
};
inline constexpr std::size_t max_retained_probes = 4000000;

// Compile-host validator. The caller must census actual retained IR, not
// copy this inventory or a metadata sidecar. Neither the census producer nor
// preservation through optimization is proved by this helper.
inline bool verify_retained_probes(const std::vector<Site>& inventory,
                                   const std::vector<RetainedProbe>& retained) {
    if (retained.empty() || retained.size() > max_retained_probes) return false;
    const auto plan = make_plan(inventory);
    if (!plan) return false;
    std::vector<unsigned char> seen(plan->canonical.size(), 0);
    for (const auto& probe : retained) {
        const auto i = static_cast<std::size_t>(probe.ordinal);
        if (i >= seen.size() || !same_site(plan->canonical[i], probe.site)) return false;
        seen[i] = 1;
    }
    return std::all_of(seen.begin(), seen.end(), [](unsigned char s) { return s != 0; });
}
} // namespace oreslang::coverage_v1
