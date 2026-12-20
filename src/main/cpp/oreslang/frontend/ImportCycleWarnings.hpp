#pragma once
#include <algorithm>
#include <map>
#include <queue>
#include <set>
#include <string>
#include <vector>

namespace oreslang::frontend {
using ImportEdges = std::map<std::string, std::set<std::string>>;

// Bounded native loader (128 units). Intersect forward and reverse reachability
// to retire a whole SCC after finding one shortest closed path from its first ID.
inline std::vector<std::string> import_cycle_warnings(const ImportEdges& edges) {
    ImportEdges reverse;
    for (const auto& [a, targets] : edges)
        for (const auto& b : targets) reverse[b].insert(a);
    std::vector<std::string> warnings;
    std::set<std::string> done;
    for (const auto& [start, targets] : edges) {
        if (done.count(start) || targets.empty()) continue;
        std::map<std::string, std::string> parent{{start, start}};
        std::queue<std::string> queue;
        queue.push(start);
        bool emitted = false;
        while (!queue.empty()) {
            auto u = queue.front();
            queue.pop();
            auto next = edges.find(u);
            if (next == edges.end()) continue;
            for (const auto& v : next->second) {
                if (v == start && !emitted) {
                    std::vector<std::string> path{start};
                    for (auto p = u; p != start; p = parent.at(p)) path.push_back(p);
                    path.push_back(start);
                    std::reverse(path.begin(), path.end());
                    std::string line = "warning[W-CIRCULAR-IMPORT] ";
                    for (std::size_t i = 0; i < path.size(); ++i) {
                        if (i) line += " -> ";
                        for (unsigned char c : path[i])
                            line += c < 32 || c == 127 ? '?' : static_cast<char>(c);
                    }
                    warnings.push_back(std::move(line));
                    emitted = true;
                }
                if (parent.emplace(v, u).second) queue.push(v);
            }
        }
        done.insert(start);
        queue.push(start);
        while (!queue.empty()) {
            auto u = queue.front();
            queue.pop();
            for (const auto& v : reverse[u])
                if (parent.count(v) && done.insert(v).second) queue.push(v);
        }
    }
    return warnings;
}
}  // namespace oreslang::frontend
