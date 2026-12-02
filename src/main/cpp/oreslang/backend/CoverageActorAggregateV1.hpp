#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>

namespace oreslang::coverage_v1 {
using Digest = std::array<std::uint8_t, 32>;
enum class SnapshotStatus { Pending, Complete, Saturated };
template<std::size_t N> struct ActorSnapshot {
    std::uint64_t incarnation;
    Digest map, session;
    SnapshotStatus status;
    std::array<std::uint32_t, N> hits;
};
// Compile-host/runtime boundary: caller supplies exact admitted incarnation
// inventory, digests and scratch. No allocation or authentication here.
// Reject invalid input before touching output; scratch may change on failure.
template<std::size_t N, std::size_t M>
std::optional<SnapshotStatus> aggregate_actor_snapshots(
    const Digest& map, const Digest& session,
    const std::array<std::uint64_t, M>& expected,
    const std::array<ActorSnapshot<N>, M>& receipts,
    std::array<bool, M>& seen, std::array<std::uint32_t, N>& out) {
    if constexpr (N == 0 || M == 0) return std::nullopt;
    if (expected[0] == 0 || !std::is_sorted(expected.begin(), expected.end()) ||
        std::adjacent_find(expected.begin(), expected.end()) != expected.end()) return std::nullopt;
    constexpr auto max = std::numeric_limits<std::uint32_t>::max();
    seen.fill(false);
    for (const auto& r : receipts) {
        auto it = std::lower_bound(expected.begin(), expected.end(), r.incarnation);
        if (it == expected.end() || *it != r.incarnation || r.map != map || r.session != session ||
            (r.status != SnapshotStatus::Complete && r.status != SnapshotStatus::Saturated)) return std::nullopt;
        const auto i = static_cast<std::size_t>(it - expected.begin());
        const bool saturated = std::find(r.hits.begin(), r.hits.end(), max) != r.hits.end();
        if (seen[i] || saturated != (r.status == SnapshotStatus::Saturated)) return std::nullopt;
        seen[i] = true;
    }
    out.fill(0);
    for (const auto& r : receipts) for (std::size_t i = 0; i < N; ++i)
        out[i] = r.hits[i] > max - out[i] ? max : out[i] + r.hits[i];
    return std::find(out.begin(), out.end(), max) != out.end() ? SnapshotStatus::Saturated : SnapshotStatus::Complete;
}
} // namespace oreslang::coverage_v1
