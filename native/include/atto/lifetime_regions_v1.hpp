#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

namespace atto::compiler {
using LifetimeEdgeV1 = std::array<int, 2>;
// Compiler-host region facts only. Does not admit source, erase provenance, or grant runtime authority.
inline std::optional<std::vector<std::uint64_t>> solve_lifetime_regions_v1(
    int points, const std::vector<std::uint64_t>& required,
    const std::vector<std::uint64_t>& allowed, const std::vector<LifetimeEdgeV1>& edges) {
    if (points < 1 || points > 64 || required.empty() || required.size() > 64 ||
        allowed.size() != required.size() || edges.size() > 4096)
        throw std::invalid_argument("E_LIFETIME_REGION_INPUT");
    const auto n = required.size();
    const auto mask = points == 64 ? UINT64_MAX : (std::uint64_t{1} << points) - 1;
    for (std::size_t i = 0; i < n; ++i)
        if (((required[i] | allowed[i]) & ~mask) != 0) throw std::invalid_argument("E_LIFETIME_REGION_INPUT");
    for (auto e : edges)
        if (e[0] < 0 || e[1] < 0 || static_cast<std::size_t>(e[0]) >= n || static_cast<std::size_t>(e[1]) >= n)
            throw std::invalid_argument("E_LIFETIME_REGION_INPUT");
    auto r = required;
    for (std::size_t i = 0; i < n; ++i) if ((r[i] & ~allowed[i]) != 0) return std::nullopt;
    for (std::size_t pass = 0; pass < n; ++pass) {
        bool changed = false;
        for (auto e : edges) {
            const auto x = static_cast<std::size_t>(e[0]), y = static_cast<std::size_t>(e[1]);
            const auto next = r[x] | r[y];
            if (next == r[x]) continue;
            if ((next & ~allowed[x]) != 0) return std::nullopt;
            r[x] = next; changed = true;
        }
        if (!changed) return r;
    }
    throw std::logic_error("E_LIFETIME_REGION_NONCONVERGENT");
}
} // namespace atto::compiler
