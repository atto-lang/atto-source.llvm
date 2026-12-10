// Host-only reference; not wired to a supervisor or durable ledger.
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>

using Uuid = std::array<std::uint8_t, 16>;
using Identity = std::array<Uuid, 4>;
enum class State { pending, accepted, running, converged, failed };

bool admit(bool authenticated, const Identity& expected, const Identity& actual,
           State current, State report, std::uint64_t previous, std::uint64_t sequence) {
    if (!authenticated || expected != actual || sequence <= previous) return false;
    for (const auto& id : expected) if (id == Uuid{}) return false;
    switch (current) {
        case State::accepted: return report == State::running || report == State::converged || report == State::failed;
        case State::running: return report == State::converged || report == State::failed;
        default: return false;
    }
}
int main() {
    Identity expected{};
    for (std::size_t i = 0; i < expected.size(); ++i) expected[i][15] = static_cast<std::uint8_t>(i+1);
    std::array<Identity, 5> variants{};
    variants.fill(expected);
    for (std::size_t i = 1; i < variants.size(); ++i) variants[i][i-1][15] = 5;
    constexpr std::uint64_t maximum = std::numeric_limits<std::uint64_t>::max();
    constexpr std::array<std::uint64_t, 6> seq{0,1,2,maximum/2,maximum/2+1,maximum};
    unsigned cases = 0, allowed = 0;
    for (int current=0;current<5;++current) for (int report=0;report<5;++report)
        for (bool auth : {false,true}) for (std::size_t v=0;v<variants.size();++v)
            for (std::size_t i=0;i<seq.size();++i) for (std::size_t j=0;j<seq.size();++j) {
                const bool edge = (current==1 && report>=2) || (current==2 && report>=3);
                const bool want = auth && v==0 && j>i && edge;
                const bool got = admit(auth,expected,variants[v],static_cast<State>(current),static_cast<State>(report),seq[i],seq[j]);
                if (got!=want) return 1;
                ++cases;
                if (got) ++allowed;
            }
    Identity nil = expected;
    nil[0] = Uuid{};
    if (admit(true,nil,nil,State::accepted,State::converged,0,1)) return 2;
    std::cout << "C++ host reference: " << cases << " cases, " << allowed << " admitted; nil control passed\n";
}
