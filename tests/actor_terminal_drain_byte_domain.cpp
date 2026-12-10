#include "oreslang/runtime/ActorTerminalDrainGate.hpp"
#include <array>
#include <cstdint>
#include <cstdio>

using Gate = oreslang::runtime::ActorTerminalDrainGate;
// Independent specification: state IDs 0..5; -1 rejects without mutation.
constexpr std::array<std::array<int, 6>, 6> next{{
    {{1,-1,-1,-1,-1,-1}}, {{-1,2,5,-1,-1,-1}},
    {{-1,-1,-1,3,-1,-1}}, {{-1,-1,-1,-1,4,5}},
    {{-1,-1,-1,-1,-1,-1}}, {{-1,-1,-1,-1,-1,-1}}
}};
// Each representative is reached using only admitted production transitions.
constexpr std::array<std::array<int, 4>, 6> prefixes{{
    {{-1,-1,-1,-1}}, {{0,-1,-1,-1}}, {{0,1,-1,-1}},
    {{0,1,3,-1}}, {{0,1,3,4}}, {{0,2,-1,-1}}
}};
constexpr bool check_domain() {
    for (unsigned s = 0; s < prefixes.size(); ++s) {
        Gate representative;
        for (int event : prefixes[s]) {
            if (event >= 0 && !representative.apply(static_cast<Gate::Event>(event))) return false;
        }
        if (static_cast<unsigned>(representative.phase()) != s) return false;
        for (unsigned event = 0; event < 256; ++event) {
            Gate g = representative;
            const int expected = event < 6 ? next[s][event] : -1;
            const auto target = expected < 0 ? s : static_cast<unsigned>(expected);
            if (g.apply(static_cast<Gate::Event>(event)) != (expected >= 0)) return false;
            if (static_cast<unsigned>(g.phase()) != target) return false;
            if (g.refundable() != (target == 4)) return false;
        }
    }
    return true;
}
// Complete finite transition relation for the single-field reducer, not a proof
// of authenticated observations, scheduler integration or resource release.
static_assert(check_domain());
int main() {
    if (!check_domain()) return 1;
    std::puts("PASS terminal drain: 1536 state/event pairs; 1500 out-of-domain pairs; 6 accepted transitions");
}
