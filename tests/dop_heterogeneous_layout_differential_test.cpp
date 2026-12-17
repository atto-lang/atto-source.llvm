#include "oreslang/runtime/DopHeterogeneousLayout.hpp"
#include <algorithm>
#include <iostream>
#include <numeric>
#include <vector>
using namespace oreslang::dop;
using Groups=std::vector<std::vector<std::uint32_t>>;
void require(bool v){if(!v)throw std::runtime_error("heterogeneous differential mismatch");}
std::size_t cases=0,cells=0,segments=0,quotas=0;
void run(const std::vector<FieldSpec>& fields,std::uint64_t n,HeterogeneousLayout kind,std::uint32_t lanes,const Groups& groups){
    const HeterogeneousPlan plan(kind,n,fields,lanes,groups);
    Groups g=groups;
    if(kind==HeterogeneousLayout::SoA){for(std::uint32_t f=0;f<fields.size();++f)g.push_back({f});}
    else if(kind!=HeterogeneousLayout::SoAoS){g.emplace_back(fields.size());std::iota(g[0].begin(),g[0].end(),0u);}
    std::uint64_t cursor=0,payload=0;
    const auto pad=[&](std::uint64_t a){while(cursor%a)++cursor;};
    const auto cell=[&](std::uint64_t r,std::uint32_t f,std::uint32_t s,std::uint64_t base){
        pad(fields[f].alignment);
        if(r<n){
            auto rel=plan.address(r,f);std::uint64_t rt=0;
            require(rel.segment==s&&rel.byte_offset==cursor-base);
            require(plan.absolute_address(r,f)==cursor);
            require(plan.try_absolute_address(r,f,&rt)&&rt==cursor);
            ++cells;
        }
        cursor+=fields[f].bytes;
    };
    require(plan.segments().size()==g.size());
    for(std::uint32_t s=0;s<g.size();++s){
        std::uint32_t a=1;for(auto f:g[s])a=std::max(a,fields[f].alignment);
        pad(a);auto base=cursor;
        if(kind==HeterogeneousLayout::AoSoA){
            for(std::uint64_t t=0;t<(n+lanes-1)/lanes;++t){
                for(auto f:g[s])for(std::uint32_t l=0;l<lanes;++l)cell(t*lanes+l,f,s,base);
                pad(a);
            }
        }else for(std::uint64_t r=0;r<n;++r){for(auto f:g[s])cell(r,f,s,base);pad(a);}
        const auto& seg=plan.segments()[s];
        require(seg.base==base&&seg.bytes==cursor-base&&seg.alignment==a);
        payload+=cursor-base;++segments;
    }
    require(plan.physical_bytes()==cursor&&plan.total_bytes()==payload);
    std::uint64_t sentinel=77;require(!plan.try_absolute_address(n,0,&sentinel)&&sentinel==77);
    require(!plan.try_absolute_address(0,static_cast<std::uint32_t>(fields.size()),&sentinel)&&sentinel==77);
    require(!plan.try_absolute_address(0,0,nullptr));
    if(cursor){
        require(HeterogeneousPlan(kind,n,fields,lanes,groups,cursor,cursor).physical_bytes()==cursor);
        bool denied=false;try{(void)HeterogeneousPlan(kind,n,fields,lanes,groups,cursor,cursor-1);}catch(const std::length_error&){denied=true;}
        require(denied);quotas+=2;
    }
    ++cases;
}
int main(){
    const std::vector<std::vector<FieldSpec>> schemas={{{1,1},{8,8},{2,2}},{{1,1},{8,8},{2,2},{4,4}},{{4,4},{8,8},{1,1}}};
    for(const auto& fields:schemas){
        for(std::uint64_t n:{0,1,2,3,5,7,8,9,17,33}){
            run(fields,n,HeterogeneousLayout::AoS,1,{});run(fields,n,HeterogeneousLayout::SoA,1,{});
            for(std::uint32_t w=1;w<=1024;w*=2)run(fields,n,HeterogeneousLayout::AoSoA,w,{});
            std::vector<std::uint32_t> order(fields.size());std::iota(order.begin(),order.end(),0u);
            do{for(std::uint32_t cuts=0;cuts<(1u<<(fields.size()-1));++cuts){
                Groups groups(1);for(std::uint32_t i=0;i<order.size();++i){
                    groups.back().push_back(order[i]);if(i+1<order.size()&&(cuts&(1u<<i)))groups.emplace_back();
                }
                run(fields,n,HeterogeneousLayout::SoAoS,1,groups);
            }}while(std::next_permutation(order.begin(),order.end()));
        }
    }
    require(cases==2790&&cells==88570);
    std::cout<<"HETEROGENEOUS_PASS cases="<<cases<<" cells="<<cells<<" segments="<<segments<<" quota_checks="<<quotas<<'\n';
}
