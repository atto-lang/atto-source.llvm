#include "oreslang/backend/ContinuationCheckpointGraphV1.hpp"
#include <cstdlib>
#include <iostream>
using oreslang::checkpoint_graph_v1::allCyclesCrossCheckpoint;
static void check(bool ok) { if (!ok) std::abort(); }
int main() {
    unsigned accept = 0, reject = 0;
    for (unsigned graph = 0; graph < 512; ++graph) {
        std::vector<std::vector<std::size_t>> edges(3);
        for (unsigned v = 0; v < 3; ++v)
            for (unsigned w = 0; w < 3; ++w)
                if (graph & (1u << (3*v+w))) edges[v].push_back(w);
        for (unsigned mask = 0; mask < 8; ++mask) {
            std::vector<bool> cut(3);
            bool reachable[3][3] = {};
            for (unsigned v = 0; v < 3; ++v) {
                cut[v] = (mask & (1u << v)) != 0;
                if (!cut[v]) for (auto w : edges[v]) reachable[v][w] = true;
            }
            // Independent transitive-closure oracle, including self loops.
            for (unsigned k = 0; k < 3; ++k)
                for (unsigned v = 0; v < 3; ++v)
                    for (unsigned w = 0; w < 3; ++w)
                        reachable[v][w] = reachable[v][w] ||
                            (reachable[v][k] && reachable[k][w]);
            bool expected = true;
            for (unsigned v = 0; v < 3; ++v) expected &= !reachable[v][v];
            check(allCyclesCrossCheckpoint(edges, cut) == expected);
            if (expected) ++accept; else ++reject;
        }
    }
    check(!allCyclesCrossCheckpoint({}, {}));
    check(!allCyclesCrossCheckpoint({{0}}, {}));
    check(!allCyclesCrossCheckpoint({{1}}, {true}));
    check(!allCyclesCrossCheckpoint({{1},{0,2},{2}}, {true,false,false}));
    check(allCyclesCrossCheckpoint({{1},{0,2},{2}}, {true,false,true}));
    check(allCyclesCrossCheckpoint({{1,1},{0}}, {true,false}));
    std::cout << "CHECKPOINT_GRAPH_PASS accepted=" << accept
              << " rejected=" << reject << " controls=6\n";
}
