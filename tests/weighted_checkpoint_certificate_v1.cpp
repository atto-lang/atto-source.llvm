// Standalone weighted checkpoint reference, not compiler integration.
#include "oreslang/backend/ContinuationCheckpointGraphV1.hpp"
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>
struct Block { std::uint64_t cost; bool cut; std::vector<std::size_t> next; };
using Rank = std::vector<std::uint64_t>;
static std::optional<Rank> certificate(const std::vector<Block>& blocks, std::uint64_t budget) {
    const auto n = blocks.size();
    if (!n || n > 4096 || !budget) return std::nullopt;
    std::vector<std::size_t> indegree(n,0), ready;
    Rank rank(n,0);
    std::size_t edges = 0;
    for (const auto& b : blocks) {
        if (!b.cost || b.cost > budget) return std::nullopt;
        for (auto w : b.next) {
            if (w >= n || ++edges > 65536) return std::nullopt;
            if (!b.cut) ++indegree[w];
        }
    }
    for (std::size_t v=0;v<n;++v) if (!indegree[v]) ready.push_back(v);
    for (std::size_t i=0;i<ready.size();++i) {
        auto v=ready[i]; const auto& b=blocks[v];
        if (b.cost > budget-rank[v]) return std::nullopt;
        auto end=rank[v]+b.cost;
        if (!b.cut) for(auto w:b.next) {
            rank[w]=std::max(rank[w],end);
            if (!--indegree[w]) ready.push_back(w);
        }
    }
    if (ready.size()!=n) return std::nullopt;
    return rank;
}
static bool visit(const std::vector<Block>& blocks, std::uint64_t budget,
                  std::size_t v, std::uint64_t spent, unsigned seen) {
    if (seen&(1u<<v)) return false;
    const auto& b=blocks[v]; auto end=spent+b.cost;
    if (end>budget) return false;
    if (b.cut) return true;
    for(auto w:b.next) if(!visit(blocks,budget,w,end,seen|(1u<<v))) return false;
    return true;
}
static bool oracle(const std::vector<Block>& blocks,std::uint64_t budget) {
    for(std::size_t v=0;v<blocks.size();++v) if(!visit(blocks,budget,v,0,0)) return false;
    return true;
}
static void require(bool ok) { if(!ok) throw std::runtime_error("weighted certificate mismatch"); }
// Exercise the actual backend graph header API with an independent path oracle.
static bool rankVisit(const std::vector<Block>& bs,std::uint64_t budget,
        const Rank& rank,std::size_t v,std::uint64_t spent,unsigned seen) {
    if ((seen&(1u<<v)) || spent>rank[v]) return false;
    const auto end=spent+bs[v].cost;
    if(end>budget) return false;
    if(bs[v].cut) return true;
    for(auto w:bs[v].next) if(!rankVisit(bs,budget,rank,w,end,seen|(1u<<v)))return false;
    return true;
}
static bool rankOracle(const std::vector<Block>& bs,std::uint64_t budget,const Rank& rank) {
    for(std::size_t v=0;v<bs.size();++v)if(!rankVisit(bs,budget,rank,v,rank[v],0))return false;
    return true;
}
static bool verify(const std::vector<Block>& bs,std::uint64_t budget,const Rank& rank) {
    std::vector<std::vector<std::size_t>> edges;
    std::vector<bool> cuts;
    Rank cost;
    for(const auto& b:bs){edges.push_back(b.next);cuts.push_back(b.cut);cost.push_back(b.cost);}
    return oreslang::checkpoint_graph_v1::verifyWeightedCheckpointRanks(edges,cuts,cost,budget,rank);
}
static void rankCensus() {
    unsigned cases=0,accepted=0,graphs=0;
    for(unsigned g=0;g<512;++g)for(unsigned cut=0;cut<8;++cut)for(unsigned cost=0;cost<8;++cost){
        std::vector<Block> bs;
        for(unsigned v=0;v<3;++v){
            Block b{1u+((cost>>v)&1u),(cut&(1u<<v))!=0,{}};
            for(unsigned w=0;w<3;++w)if(g&(1u<<(3*v+w)))b.next.push_back(w);
            bs.push_back(b);
        }
        for(std::uint64_t budget=1;budget<=3;++budget){
            bool exists=false;
            for(std::uint64_t a=0;a<=budget;++a)for(std::uint64_t b=0;b<=budget;++b)for(std::uint64_t c=0;c<=budget;++c){
                Rank rank{a,b,c};bool expected=rankOracle(bs,budget,rank);
                require(verify(bs,budget,rank)==expected);
                ++cases;if(expected){++accepted;exists=true;}
            }
            auto generated=certificate(bs,budget);require(generated.has_value()==exists);
            if(generated)require(verify(bs,budget,*generated));
            ++graphs;
        }
    }
    require(verify({{1,false,{1}},{1,true,{}}},4,{1,3}));
    require(!verify({{1,false,{1}},{1,true,{}}},4,{0,0}));
    require(!verify({{1,true,{1}}},4,{0}));
    require(!verify({{0,true,{}}},4,{0}));
    require(!verify({{1,false,{0}}},4,{0}));
    require(!verify({{1,true,{}}},4,{}));
    auto max=std::numeric_limits<std::uint64_t>::max();
    require(!verify({{max,false,{1}},{1,true,{}}},max,{0,max}));
    require(!verify(std::vector<Block>(4097,{1,true,{}}),1,Rank(4097,0)));
    require(!verify({{1,true,std::vector<std::size_t>(65537,0)}},1,{0}));
    require(cases==3244032&&graphs==98304);
    std::cout<<"RANK_VERIFIER_PASS cases="<<cases<<" accepted="<<accepted<<" rejected="<<cases-accepted<<" graphs="<<graphs<<"\n";
}

int main() {
    rankCensus();
    unsigned cases=0,accepted=0;
    for(unsigned g=0;g<512;++g) for(unsigned cut=0;cut<8;++cut) for(unsigned cost=0;cost<8;++cost) {
        std::vector<Block> blocks;
        for(unsigned v=0;v<3;++v) {
            Block b{1u+((cost>>v)&1u), (cut&(1u<<v))!=0, {}};
            for(unsigned w=0;w<3;++w) if(g&(1u<<(3*v+w))) b.next.push_back(w);
            blocks.push_back(b);
        }
        for(std::uint64_t budget=1;budget<=6;++budget) {
            auto result=certificate(blocks,budget);
            require(result.has_value()==oracle(blocks,budget));
            if(result) {
                ++accepted;
                for(std::size_t v=0;v<blocks.size();++v) {
                    require((*result)[v]+blocks[v].cost<=budget);
                    if(!blocks[v].cut) for(auto w:blocks[v].next) require((*result)[w]>=(*result)[v]+blocks[v].cost);
                }
            }
            ++cases;
        }
    }
    require(cases==196608);
    require(!certificate({{1,false,{0}}},6));
    require(certificate({{1,true,{0}}},1)==Rank{0});
    require(!certificate({{2,false,{1}},{2,true,{}}},3));
    require(certificate({{2,false,{1,1}},{2,true,{}}},4)==Rank{0,2});
    require(!certificate({{1,true,{1}}},3));
    require(!certificate({{0,true,{}}},3));
    require(!certificate({{1,false,{}}},0));
    require(!certificate({{1,false,{1}},{1,false,{1}}},6));
    require(!certificate({{std::numeric_limits<std::uint64_t>::max(),false,{1}},{1,true,{}}},std::numeric_limits<std::uint64_t>::max()));
    std::cout<<"WEIGHTED_CERTIFICATE_PASS cases="<<cases<<" accepted="<<accepted<<" rejected="<<cases-accepted<<" controls=9\n";
}
