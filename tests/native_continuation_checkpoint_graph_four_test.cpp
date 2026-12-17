#include "oreslang/backend/ContinuationCheckpointGraphV1.hpp"
#include <cstdlib>
#include <iostream>
using oreslang::checkpoint_graph_v1::allCyclesCrossCheckpoint;
// Independent oracle: enumerate all simple directed cycles of length 1..4.
static bool cycle(const std::vector<std::vector<std::size_t>>& edges, unsigned mask, unsigned start, unsigned v, unsigned visited) {
    if (mask & (1u << v)) return false;
    for (auto w : edges[v]) {
        if (w == start) return true;
        if (!(visited & (1u << w)) && cycle(edges, mask, start, static_cast<unsigned>(w), visited | (1u << w))) return true;
    }
    return false;
}
int main() {
    unsigned accept=0,reject=0;
    for (unsigned graph=0;graph<65536;++graph) {
        std::vector<std::vector<std::size_t>> edges(4);
        for(unsigned v=0;v<4;++v) for(unsigned w=0;w<4;++w) if(graph&(1u<<(4*v+w))) edges[v].push_back(w);
        for(unsigned mask=0;mask<16;++mask) {
            std::vector<bool> cuts(4);
            bool expected=true;
            for(unsigned v=0;v<4;++v) {cuts[v]=(mask&(1u<<v))!=0; if(cycle(edges,mask,v,v,1u<<v)) expected=false;}
            if(allCyclesCrossCheckpoint(edges,cuts)!=expected) std::abort();
            if(expected) ++accept; else ++reject;
        }
    }
    std::cout<<"CHECKPOINT_GRAPH_4_PASS accepted="<<accept<<" rejected="<<reject<<" total="<<(accept+reject)<<'\n';
}
