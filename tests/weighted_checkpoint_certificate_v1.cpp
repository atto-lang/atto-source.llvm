// Standalone weighted checkpoint reference, not compiler integration.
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
int main() {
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
