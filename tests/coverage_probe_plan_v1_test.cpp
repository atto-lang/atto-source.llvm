#include "oreslang/backend/CoverageProbePlanV1.hpp"
#include <array>
#include <cstdlib>
#include <iostream>

using namespace oreslang::coverage_v1;
static void require(bool condition) { if (!condition) std::abort(); }
int main() {
    const std::vector<Site> canonical = {
        {"f@10#branch", "branch", "f", "u.atto", 10, 1},
        {"f@1#function", "function", "f", "u.atto", 1, 1},
        {"f@2#error", "error", "f", "u.atto", 2, 1},
        {u8"f@3#cleanup-é", "cleanup", "f", "u.atto", 3, 1}
    };
    // Sort by literal byte order: '#' precedes '0', so function is first.
    const std::array<std::size_t, 4> expected = {1, 0, 2, 3};
    std::array<std::size_t, 4> perm = {0, 1, 2, 3};
    unsigned permutations = 0;
    unsigned rejected = 0;
    do {
        std::vector<Site> input;
        for (auto i : perm) input.push_back(canonical[i]);
        const auto plan = make_plan(input);
        require(plan.has_value());
        for (std::size_t i = 0; i < expected.size(); ++i)
            require(same_site(plan->canonical[i], canonical[expected[i]]));
        std::array<std::uint32_t, 4> counters{};
        for (std::size_t i = 0; i < perm.size(); ++i) {
            const auto rank = plan->rank_by_input[i];
            require(same_site(plan->canonical[rank], input[i]));
            counters[rank] += rank + 1;
        }
        require(counters == std::array<std::uint32_t, 4>{1,2,3,4});
        require(verify_lowered_sites(input, plan->canonical));
        auto wrong = plan->canonical;
        std::swap(wrong[0], wrong[1]);
        require(!verify_lowered_sites(input, wrong)); ++rejected;
        wrong = plan->canonical; wrong.pop_back();
        require(!verify_lowered_sites(input, wrong)); ++rejected;
        wrong = plan->canonical; wrong[0].kind = "cleanup";
        require(!verify_lowered_sites(input, wrong)); ++rejected;
        wrong = plan->canonical; wrong[0].line += 1;
        require(!verify_lowered_sites(input, wrong)); ++rejected;
        ++permutations;
    } while (std::next_permutation(perm.begin(), perm.end()));
    auto invalid = canonical;
    invalid[1].semantic_id = invalid[0].semantic_id;
    require(!make_plan(invalid)); ++rejected;
    require(!make_plan({})); ++rejected;
    for (const auto& id : std::vector<std::string>{"", "\x7f", "\xc2\x85", "\xc0\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xe2\x82", std::string(513, 'a')}) {
        invalid = canonical; invalid[0].semantic_id = id;
        require(!make_plan(invalid)); ++rejected;
    }
    invalid = canonical; invalid[0].column = 0;
    require(!make_plan(invalid)); ++rejected;
    invalid = canonical; invalid[0].kind = "unknown";
    require(!make_plan(invalid)); ++rejected;
    require(valid_id(std::string(512, 'a')));
    require(valid_id(u8"é🙂"));
    require(byte_less("z", u8"é"));
    require(byte_less(u8"é", u8"🙂"));
    std::cout << permutations << " permutations; " << rejected << " rejected invalid plans/maps\n";
}
