#include "atto/lifetime_regions_v1.hpp"
#include <iostream>
#include <cstdlib>
using atto::compiler::LifetimeEdgeV1;
using atto::compiler::solve_lifetime_regions_v1;
using Mask = std::vector<std::uint64_t>;
static bool sub(std::uint64_t a, std::uint64_t b) { return (a&b)==a; }
static void require(bool ok) { if(!ok) std::abort(); }
int main() {
    const std::vector<LifetimeEdgeV1> pairs{{0,1},{0,2},{1,0},{1,2},{2,0},{2,1}};
    std::vector<Mask> masks(64,Mask(3));
    for(unsigned i=0;i<64;++i) for(unsigned j=0;j<3;++j) masks[i][j]=(i>>(2*j))&3;
    std::uint64_t cases=0,feasible=0,rejected=0,assignments=0;
    for(unsigned g=0;g<64;++g) {
        std::vector<LifetimeEdgeV1> edges;
        for(unsigned i=0;i<6;++i) if((g&(1U<<i))!=0) edges.push_back(pairs[i]);
        std::vector<Mask> candidates;
        for(const auto& a:masks) {
            bool valid=true; for(auto e:edges) valid &= sub(a[e[1]],a[e[0]]);
            if(valid) candidates.push_back(a);
        }
        for(const auto& r:masks) for(const auto& u:masks) {
            std::optional<Mask> least;
            for(const auto& a:candidates) {
                ++assignments; bool valid=true;
                for(unsigned i=0;i<3;++i) valid &= sub(r[i],a[i]) && sub(a[i],u[i]);
                if(valid) { if(!least) least=a; else for(unsigned i=0;i<3;++i) (*least)[i]&=a[i]; }
            }
            const auto result=solve_lifetime_regions_v1(2,r,u,edges);
            require(result==least);
            ++cases; if(result) ++feasible; else ++rejected;
        }
    }
    Mask r(64),u(64,UINT64_MAX); const auto high=std::uint64_t{1}<<63; r[63]=high;
    std::vector<LifetimeEdgeV1> chain; for(int i=0;i<63;++i) chain.push_back({i,i+1}); chain.push_back({63,0});
    const auto solved=solve_lifetime_regions_v1(64,r,u,chain); require(solved.has_value());
    for(auto x:*solved) require(x==high);
    require(r[0]==0); u[0]=0; require(!solve_lifetime_regions_v1(64,r,u,chain));
    int malformed=0;
    try { (void)solve_lifetime_regions_v1(65,r,u,chain); } catch(const std::invalid_argument&) { ++malformed; }
    try { (void)solve_lifetime_regions_v1(1,{2},{3},{}); } catch(const std::invalid_argument&) { ++malformed; }
    try { (void)solve_lifetime_regions_v1(1,{1},{0},{{0,1}}); } catch(const std::invalid_argument&) { ++malformed; }
    require(malformed==3 && cases==262144 && feasible==23094 && rejected==239050 && assignments==3702784);
    std::cout<<"cases="<<cases<<" feasible="<<feasible<<" rejected="<<rejected<<" assignments="<<assignments<<" malformed="<<malformed<<'\n';
}
