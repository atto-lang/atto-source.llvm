#include "CarrierProbePolicy.hpp"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <limits>
using namespace oreslang::numa;
static void check(bool ok){if(!ok) std::abort();}
int main(){
    const Location a{0,0,10,20,30,0};
    const auto p=Plan::build({a,{1,0,10,20,30,0},{2,0,11,21,30,0},{3,1,10,20,30,1}});
    check(p.has_value());
    ProbeCursor c;
    check(c.next(*p,0,4,false).count==0);
    check(c.next(*p,0,3,true).count==0);
    check(c.next(*p,0,5,true).count==0);
    check(c.next(*p,4,4,true).count==0);
    check(c.next(*p,0,4,true,0).count==0);
    for(int i=0;i<3;++i){
        auto b=c.next(*p,0,4,true);
        check(!b.global && b.count==3 && b.lanes[0]==1);
    }
    check(c.next(*p,0,4,true).global);
    std::uint64_t batches=0, selections=0;
    for(std::size_t n=2;n<=Plan::max_lanes;++n){
        const auto plan=Plan::build(std::vector<Location>(n));
        check(plan.has_value());
        for(auto home:{std::size_t{0},n-1}){
            ProbeCursor cursor;
            std::vector<bool> visited(n);
            for(std::size_t i=0;i<4*(n-1);++i){
                auto b=cursor.next(*plan,home,n,true,1);
                check(b.count==1 && b.global==(i%4==3));
                check(b.lanes[0]<n && b.lanes[0]!=home);
                if(b.global){
                    check(!visited[b.lanes[0]]);
                    visited[b.lanes[0]]=true;
                }
                ++batches; ++selections;
            }
            for(std::size_t i=0;i<n;++i)check(visited[i]==(i!=home));
            for(unsigned i=0;i<4;++i){
                auto b=cursor.next(*plan,home,n,true,std::numeric_limits<std::size_t>::max());
                check(b.count==std::min(n-1,ProbeCursor::max_probes));
                std::vector<bool> seen(n);
                for(std::size_t j=0;j<b.count;++j){
                    auto v=b.lanes[j];
                    check(v<n && v!=home && !seen[v]);seen[v]=true;++selections;
                }
                ++batches;
            }
        }
    }
    std::cout<<"CARRIER_PROBE_PASS "<<batches<<" batches "<<selections<<" selections\n";
}
