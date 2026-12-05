#pragma once
#include <cstddef>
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
} // namespace oreslang::checkpoint_graph_v1
