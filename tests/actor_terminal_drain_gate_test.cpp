#include "oreslang/runtime/ActorTerminalDrainGate.hpp"
#include <array>
#include <cassert>
#include <cstdio>

int main() {
    using Gate = oreslang::runtime::ActorTerminalDrainGate;
    // Independent transition table: -1 rejects without mutation.
    constexpr std::array<std::array<int, 6>, 6> next{{
        {{1,-1,-1,-1,-1,-1}}, {{-1,2,5,-1,-1,-1}},
        {{-1,-1,-1,3,-1,-1}}, {{-1,-1,-1,-1,4,5}},
        {{-1,-1,-1,-1,-1,-1}}, {{-1,-1,-1,-1,-1,-1}}
    }};
    constexpr int histories = 279936;
    int checks = 0;
    for (int h = 0; h < histories; ++h) {
        Gate g;
        int state = 0, code = h;
        for (int step = 0; step < 7; ++step, code /= 6) {
            const auto e = static_cast<unsigned>(code % 6);
            const int expected = next[static_cast<unsigned>(state)][e];
            assert(g.apply(static_cast<Gate::Event>(e)) == (expected >= 0)); ++checks;
            if (expected >= 0) state = expected;
            assert(static_cast<int>(g.phase()) == state); ++checks;
            assert(g.refundable() == (state == 4)); ++checks;
            assert(!g.apply(static_cast<Gate::Event>(255))); ++checks;
        }
    }
    std::printf("PASS NATIVE_TERMINAL_DRAIN histories=%d transitions=%d checks=%d\n", histories, histories * 7, checks);
}
