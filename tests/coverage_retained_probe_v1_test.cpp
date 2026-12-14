#include "oreslang/backend/CoverageRetainedProbeV1.hpp"
#include <array>
#include <cstdlib>
#include <iostream>
#include <set>
using namespace oreslang::coverage_v1;
static void require(bool v) { if (!v) std::abort(); }
int main() {
    const Site a{"u::f/0", "function", "f/0", "u.atto", 1, 1};
    const Site b{"u::f/0/site/0", "error", "f/0", "u.atto", 2, 1};
    const Site c{"u::f/0@3:1#cleanup", "cleanup", "f/0", "u.atto", 3, 1};
    const std::vector<Site> inventory{c,a,b};
    const std::array<RetainedProbe,5> alphabet{{{0,a},{1,b},{2,c},{1,c},{3,a}}};
    std::size_t checked = 0, accepted = 0;
    std::size_t cases = 1;
    for (std::size_t len = 0; len <= 5; ++len, cases *= alphabet.size()) {
        for (std::size_t encoded = 0; encoded < cases; ++encoded) {
            std::vector<RetainedProbe> retained;
            std::set<std::size_t> labels;
            auto digits = encoded;
            for (std::size_t j = 0; j < len; ++j) {
                const auto label = digits % alphabet.size(); digits /= alphabet.size();
                retained.push_back(alphabet[label]); labels.insert(label);
            }
            const bool expected = labels == std::set<std::size_t>{0,1,2};
            require(verify_retained_probes(inventory, retained) == expected);
            accepted += expected ? 1u : 0u;
            ++checked;
        }
    }
    require(checked == 3906 && accepted == 192);
    std::vector<RetainedProbe> correct{{0,a},{1,b},{2,c}};
    auto changed = correct; changed[1].site.line += 1;
    require(!verify_retained_probes(inventory, changed));
    changed = correct; changed[1].site.kind = "region";
    require(!verify_retained_probes(inventory, changed));
    changed = correct; changed[1].site.file = "other.atto";
    require(!verify_retained_probes(inventory, changed));
    changed = correct; changed[1].site.symbol = "g/0";
    require(!verify_retained_probes(inventory, changed));
    changed = correct; changed[1].site.column += 1;
    require(!verify_retained_probes(inventory, changed));
    require(!verify_retained_probes({a,a,b,c}, correct));
    std::cout << checked << " bounded census sequences, " << accepted << " valid; 6 additional metadata controls\n";
}
