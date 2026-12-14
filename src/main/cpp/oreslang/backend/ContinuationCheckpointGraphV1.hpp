#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace oreslang::checkpoint_graph_v1 {
// Remove outgoing edges from certified checkpoint blocks. A DAG in the
// remaining graph proves every directed cycle intersects a checkpoint.
// Check all blocks, including unreachable ones, conservatively. Compiler
// metadata alone is not a certificate: the caller must validate the cuts.
inline bool allCyclesCrossCheckpoint(
        const std::vector<std::vector<std::size_t>>& successors,
        const std::vector<bool>& checkpoint) {
    const auto n = successors.size();
    if (n != checkpoint.size() || n == 0) return false;
    std::vector<std::size_t> indegree(n, 0), ready;
    ready.reserve(n);
    for (std::size_t v = 0; v < n; ++v) {
        for (const auto w : successors[v]) {
            if (w >= n) return false;
            if (!checkpoint[v]) ++indegree[w];
        }
    }
    for (std::size_t v = 0; v < n; ++v)
        if (!indegree[v]) ready.push_back(v);
    for (std::size_t i = 0; i < ready.size(); ++i) {
        const auto v = ready[i];
        if (!checkpoint[v])
            for (const auto w : successors[v])
                if (--indegree[w] == 0) ready.push_back(w);
    }
    return ready.size() == n;
}
// Validate supplied ranks without constructing a topological order. This is
// a weighted segment certificate, not proof that a conditional reduction
// gate yields. The caller must independently establish sound costs, full
// successor lists and genuine checkpoint reset semantics.
inline bool verifyWeightedCheckpointRanks(
        const std::vector<std::vector<std::size_t>>& successors,
        const std::vector<bool>& checkpoint,
        const std::vector<std::uint64_t>& cost,
        std::uint64_t budget,
        const std::vector<std::uint64_t>& rank) {
    const auto n=successors.size();
    if (n==0 || n>4096 || checkpoint.size()!=n || cost.size()!=n ||
            rank.size()!=n || budget==0) return false;
    std::size_t edges=0;
    for (std::size_t v=0;v<n;++v) {
        if (rank[v]>budget || cost[v]==0 || cost[v]>budget-rank[v]) return false;
        const auto end=rank[v]+cost[v];
        for (auto w:successors[v]) {
            if (w>=n || ++edges>65536 || (!checkpoint[v] && rank[w]<end)) return false;
        }
    }
    return true;
}
} // namespace oreslang::checkpoint_graph_v1
