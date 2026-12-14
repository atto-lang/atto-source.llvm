#pragma once

// Compiler-host planning only. This is not a guest runtime or a proof of
// complete typed-IR enumeration. The caller must independently report retained
// probes after lowering and bind the map to the exact emitted artifact.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace oreslang::coverage_v1 {
struct Site {
    std::string semantic_id, kind, symbol, file;
    std::uint32_t line, column;
};
struct Plan {
    std::vector<Site> canonical;
    std::vector<std::uint32_t> rank_by_input;
};
inline constexpr std::size_t max_sites = 1000000;

// Same byte bound and Unicode Cc exclusion as the Rust v1 collector. Reject
// malformed UTF-8, overlong encodings, surrogate values and out-of-range scalars.
inline bool valid_id(std::string_view s) {
    if (s.empty() || s.size() > 512) return false;
    for (std::size_t i = 0; i < s.size();) {
        const auto first = static_cast<unsigned char>(s[i++]);
        std::uint32_t cp = first;
        unsigned rest = 0;
        std::uint32_t minimum = 0;
        if (first >= 0xc2 && first <= 0xdf) { cp = first & 0x1fu; rest = 1; minimum = 0x80; }
        else if (first >= 0xe0 && first <= 0xef) { cp = first & 0x0fu; rest = 2; minimum = 0x800; }
        else if (first >= 0xf0 && first <= 0xf4) { cp = first & 0x07u; rest = 3; minimum = 0x10000; }
        else if (first >= 0x80) return false;
        if (rest > s.size() - i) return false;
        for (unsigned j = 0; j < rest; ++j) {
            const auto c = static_cast<unsigned char>(s[i++]);
            if ((c & 0xc0u) != 0x80u) return false;
            cp = (cp << 6u) | (c & 0x3fu);
        }
        if (cp < minimum || cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfffu) ||
            cp < 0x20u || (cp >= 0x7fu && cp <= 0x9fu)) return false;
    }
    return true;
}
inline bool valid_kind(std::string_view k) {
    return k == "function" || k == "region" || k == "branch" || k == "condition" ||
        k == "error" || k == "cleanup" || k == "ownership" || k == "cancellation" ||
        k == "actor" || k == "resource";
}
inline bool valid_site(const Site& s) {
    return valid_id(s.semantic_id) && valid_id(s.symbol) && valid_id(s.file) &&
        valid_kind(s.kind) && s.line != 0 && s.column != 0;
}
inline bool byte_less(std::string_view a, std::string_view b) {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
        [](char x, char y) { return static_cast<unsigned char>(x) < static_cast<unsigned char>(y); });
}
inline bool same_site(const Site& a, const Site& b) {
    return a.semantic_id == b.semantic_id && a.kind == b.kind && a.symbol == b.symbol &&
        a.file == b.file && a.line == b.line && a.column == b.column;
}
inline std::optional<Plan> make_plan(const std::vector<Site>& inventory) {
    if (inventory.empty() || inventory.size() > max_sites) return std::nullopt;
    for (const auto& site : inventory) if (!valid_site(site)) return std::nullopt;
    std::vector<std::size_t> order(inventory.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return byte_less(inventory[a].semantic_id, inventory[b].semantic_id);
    });
    Plan out;
    out.canonical.reserve(order.size());
    out.rank_by_input.resize(order.size());
    for (std::size_t ordinal = 0; ordinal < order.size(); ++ordinal) {
        const auto old = order[ordinal];
        const auto& site = inventory[old];
        if (!out.canonical.empty() && out.canonical.back().semantic_id == site.semantic_id)
            return std::nullopt;
        out.canonical.push_back(site);
        out.rank_by_input[old] = static_cast<std::uint32_t>(ordinal);
    }
    return out;
}
// Lowered vector position is the physical counter ordinal. Never sort this
// input: doing so would conceal an ordinal mismatch or a missing probe.
inline bool verify_lowered_sites(const std::vector<Site>& inventory,
                                 const std::vector<Site>& lowered) {
    if (inventory.size() != lowered.size()) return false;
    const auto plan = make_plan(inventory);
    if (!plan) return false;
    for (std::size_t i = 0; i < lowered.size(); ++i)
        if (!same_site(plan->canonical[i], lowered[i])) return false;
    return true;
}
} // namespace oreslang::coverage_v1
