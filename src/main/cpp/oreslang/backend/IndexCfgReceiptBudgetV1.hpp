#pragma once
#include <cstddef>
#include <string_view>

namespace oreslang::index_cfg_receipt_budget_v1 {
inline constexpr std::size_t limit = 1u << 20;
// The logical unit validator separately enforces canonical UTF-8 grammar.
// Reserve both JSON string delimiters and the CLI's final newline.
inline bool quoted_unit_fits(std::string_view unit, std::size_t cap = limit) {
    if (cap < 3 || unit.size() > cap - 3) return false;
    auto remaining = cap - 3 - unit.size();
    for (char ch : unit) {
        if (ch == '"') {
            if (remaining == 0) return false;
            --remaining;
        }
    }
    return true;
}
inline bool body_fits(std::size_t bytes, std::size_t cap = limit) {
    // The API returns the body without the newline; CLI appends one byte.
    return bytes < cap;
}
} // namespace oreslang::index_cfg_receipt_budget_v1
