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
// Independent accepted-prefix language, shared with JS, Rust and Cranelift.
static bool check_histories() {
    constexpr unsigned domain[]{0,1,2,3,4,5,255};
    constexpr unsigned words[][4]{{0,1,3,4},{0,1,3,5},{0,2,0,0}};
    constexpr unsigned lengths[]{4,4,2};
    unsigned histories=0, steps=0, terminal=0, refunds=0;
    unsigned count=1;
    for (unsigned length=0; length<=7; ++length, count*=7) {
        for (unsigned n=0; n<count; ++n) {
            Gate gate;
            unsigned accepted[4]{}, used=0, code=n;
            for (unsigned i=0; i<length; ++i) {
                const auto event=domain[code%7]; code/=7;
                bool admit=false;
                for (unsigned w=0; w<3; ++w) {
                    if (used>=lengths[w] || words[w][used]!=event) continue;
                    bool prefix=true;
                    for (unsigned j=0; j<used; ++j) prefix &= words[w][j]==accepted[j];
                    admit |= prefix;
                }
                if (gate.apply(static_cast<Gate::Event>(event))!=admit) return false;
                if (admit) accepted[used++]=event;
                const unsigned phase = (used==2 && accepted[1]==2) || (used==4 && accepted[3]==5) ? 5 : used;
                if (static_cast<unsigned>(gate.phase())!=phase || gate.refundable()!=(phase==4)) return false;
                ++steps;
            }
            ++histories;
            const auto phase=static_cast<unsigned>(gate.phase());
            terminal+=phase==4 || phase==5;
            refunds+=gate.refundable();
        }
    }
    if (histories!=960800 || steps!=6565468 || terminal!=208149 || refunds!=7422) return false;
    std::printf("PASS bounded histories histories=%u steps=%u terminal=%u refunds=%u\n", histories, steps, terminal, refunds);
    return true;
}
int main() {
    if (!check_domain() || !check_histories()) return 1;
    std::puts("PASS terminal drain: 1536 state/event pairs; 1500 out-of-domain pairs; 6 accepted transitions");
}
