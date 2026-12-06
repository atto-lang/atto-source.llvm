#include "CarrierTopologyPlan.hpp"
#include <cstdlib>
#include <iostream>
#include <limits>
using namespace oreslang::numa;
static void check(bool ok){if(!ok) std::abort();}
int main(){
    const Location a{0,0,10,20,30,0};
    const std::vector<Location> ls{a,{1,0,10,20,30,0},{2,0,11,20,30,0},{3,0,12,21,30,0},{4,0,13,22,31,0},{16,1,10,20,30,1},{}};
    const std::size_t expected[]{0,0,1,2,3,4,4};
    for(std::size_t i=0;i<ls.size();++i)check(tier(a,ls[i])==expected[i]);
    check(!Plan::build({}));
    check(!Plan::build({Location{-1,0,-1,-1,-1,-1}}));
    check(!Plan::build({Location{0,-1,1,-1,-1,-1}}));
    check(!Plan::build(std::vector<Location>(513)));
    auto one=Plan::build({Location{}});check(one.has_value());check(!one->victim(0,0,0));
    std::uint64_t cases=0;
    for(int n=2;n<=64;++n){
        std::vector<Location> loc;
        for(int i=0;i<n;++i)loc.push_back({i,i/32,i/2,i/4,i/16,i/32});
        auto plan=Plan::build(loc);check(plan.has_value());
        for(int thief=0;thief<n;++thief)for(auto rot:{std::numeric_limits<std::int32_t>::min(),std::numeric_limits<std::int32_t>::min()+1,-1,0,1,std::numeric_limits<std::int32_t>::max()-1,std::numeric_limits<std::int32_t>::max()})
            for(bool global:{false,true}){
                std::vector<bool> seen(static_cast<std::size_t>(n));
                for(int k=0;k<n-1;++k){
                    auto v=global?plan->global_victim(thief,k,rot):plan->victim(thief,k,rot);
                    check(v && *v<seen.size() && *v!=static_cast<std::size_t>(thief) && !seen[*v]);
                    seen[*v]=true;++cases;
                }
            }
    }
    for(std::size_t n=2;n<=128;++n){
        auto p=Plan::build(std::vector<Location>(n));check(p.has_value());
        for(std::size_t thief=0;thief<n;++thief){
            std::vector<bool> seen(n);
            for(std::size_t sweep=0;sweep<n;++sweep)
                for(std::size_t k=0;k<n-1 && k<8;++k)seen[*p->global_victim(thief,k,static_cast<std::int32_t>(sweep))]=true;
            for(std::size_t v=0;v<n;++v)check(seen[v]==(v!=thief));
        }
    }
    std::cout<<"NUMA_HOST_PLAN_PASS "<<cases<<" rank selections\n";
}
