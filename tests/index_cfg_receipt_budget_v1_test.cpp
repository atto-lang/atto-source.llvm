#include "IndexCfgReceiptBudgetV1.hpp"
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>
namespace budget = oreslang::index_cfg_receipt_budget_v1;
static void require(bool p) { if (!p) throw std::runtime_error("budget mismatch"); }
static std::string quoted(const std::string& key) {
    std::string out = "\"";
    for (char c : key) {
        if (c == '"') out += '\\';
        out += c;
    }
    return out + "\"";
}
int main() {
    const std::vector<std::string> atoms{"a", "é", "日", "😀", "\"", "/"};
    std::uint64_t comparisons = 0, mutants = 0, keys = 0;
    for (unsigned length = 0, count = 1; length <= 5; ++length, count *= 6) {
        for (unsigned code = 0; code < count; ++code) {
            auto n = code;
            std::string key = "a";
            for (unsigned i = 0; i < length; ++i) { key += atoms[n % 6]; n /= 6; }
            key += 'b';
            if (key.find("//") != std::string::npos) continue;
            ++keys;
            const auto wire = quoted(key) + '\n';
            for (std::size_t cap = 0; cap <= 40; ++cap) {
                bool expected = wire.size() <= cap;
                require(budget::quoted_unit_fits(key, cap) == expected);
                require(budget::body_fits(wire.size()-1,cap) == expected);
                mutants += (key.size()+3 <= cap) != expected;
                ++comparisons;
            }
        }
    }
    const auto L = budget::limit;
    for (const auto& key : {std::string(L-3,'x'), std::string((L-3)/2,'"')+"x"}) {
        require(quoted(key).size()+1 == L);
        require(budget::quoted_unit_fits(key));
        require(!budget::quoted_unit_fits(key+"x"));
    }
    require(budget::body_fits(L-1)); require(!budget::body_fits(L));
    require(!budget::body_fits(std::numeric_limits<std::size_t>::max()));
    require(!budget::body_fits(0,0));
    require(!budget::quoted_unit_fits("x",2));
    require(budget::quoted_unit_fits("x",4));
    require(mutants > 0);
    std::cout << "LLVM_CFG_BUDGET_COMPONENT_PASS keys=" << keys << " comparisons=" << comparisons
              << " raw_only_mutant=" << mutants << " boundaries=10\n";
}
