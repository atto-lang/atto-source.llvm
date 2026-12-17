#pragma once
#include "atto/lifetime_regions_v1.hpp"
#include <utility>

namespace atto::compiler {
enum class SharedReturnStatusV1 { accepted, infeasible, unproven_origin };
struct SharedReturnV1 {
    SharedReturnStatusV1 status;
    std::vector<std::uint64_t> regions;
    std::uint64_t origin_slots;
};
// Trusted compiler-owned facts, not a guest ABI or body verifier.
inline SharedReturnV1 instantiate_shared_return_v1(
    int points, int binders, const std::vector<int>& inputs, int result,
    const std::vector<int>& origins, const std::vector<LifetimeEdgeV1>& edges,
    const std::vector<std::uint64_t>& required, const std::vector<std::uint64_t>& allowed,
    std::uint64_t uses) {
    const auto invalid=[](){throw std::invalid_argument("E_LIFETIME_REGION_INPUT");};
    const auto index=[](int x,int n){return x>=0&&x<n;};
    if(points<1||points>64||binders<1||binders>64||inputs.empty()||inputs.size()>64||
       required.size()!=inputs.size()||allowed.size()!=inputs.size()||origins.empty()||
       origins.size()>inputs.size()||edges.size()>4096||!index(result,binders))invalid();
    const auto mask=UINT64_MAX>>(64-points);
    if(uses&~mask)invalid();
    for(std::size_t i=0;i<inputs.size();i++)
        if(!index(inputs[i],binders)||((required[i]|allowed[i])&~mask))invalid();
    for(auto e:edges)if(!index(e[0],binders)||!index(e[1],binders))invalid();
    std::uint64_t slots=0;
    for(int i:origins){
        if(!index(i,static_cast<int>(inputs.size())))invalid();
        const auto bit=std::uint64_t{1}<<i;
        if(slots&bit)invalid();
        slots|=bit;
    }
    std::uint64_t reach=std::uint64_t{1}<<result;
    for(int pass=0;pass<binders;pass++){
        const auto old=reach;
        for(auto e:edges)if(reach&(std::uint64_t{1}<<e[1]))reach|=std::uint64_t{1}<<e[0];
        if(reach==old)break;
    }
    for(int i:origins)if(!(reach&(std::uint64_t{1}<<inputs[i])))
        return {SharedReturnStatusV1::unproven_origin,{},0};
    std::vector<std::uint64_t> lo(binders,0),up(binders,mask);
    for(std::size_t i=0;i<inputs.size();i++){lo[inputs[i]]|=required[i];up[inputs[i]]&=allowed[i];}
    lo[result]|=uses;
    auto regions=solve_lifetime_regions_v1(points,lo,up,edges);
    if(!regions)return {SharedReturnStatusV1::infeasible,{},0};
    return {SharedReturnStatusV1::accepted,std::move(*regions),slots};
}
}
