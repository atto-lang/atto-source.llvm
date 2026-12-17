#include <set>
#include "CarrierProbePolicy.hpp"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <limits>
using namespace oreslang::numa;
static void check(bool ok){if(!ok) std::abort();}
static void audit_mixed_topology(){
 uint64_t batches=0, invalid=0, permutations=0;
 check(!Plan::build({})); check(!Plan::build(std::vector<Location>(513)));
 check(!Plan::build({{-1,0,0,0,0,0}}));
 check(tier({0,0,0,0,0,0},{1,1,0,0,0,1})==4);
 for(size_t n=2;n<=512;++n){
  std::vector<Location> loc;
  for(size_t i=0;i<n;++i) loc.push_back(i%11==0?Location{}:Location{int(i),int(i/64),int(i/2),int(i/4),int(i/16),int(i/64)});
  auto p=Plan::build(loc); check(p.has_value());
  for(size_t h:std::set<size_t>{0,n/2,n-1}){
   for(int32_t rot:{INT32_MIN,-1,0,1,INT32_MAX}){
    for(bool global:{false,true}){
     std::vector<bool> seen(n); size_t last=0;
     for(size_t j=0;j<n-1;++j){
      auto v=global?p->global_victim(h,j,rot):p->victim(h,j,rot);
      check(v && *v<n && *v!=h && !seen[*v]); seen[*v]=true;
      if(!global){ auto t=tier(loc[h],loc[*v]); check(t && *t>=last); last=*t; }
     }
     ++permutations;
    }
   }
   ProbeCursor c; std::vector<bool> global_seen(n);
   for(size_t t=0;t<4*(n-1);++t){
    check(c.next(*p,h,n,false,1).count==0); ++invalid;
    check(c.next(*p,h,n,true,0).count==0); ++invalid;
    check(c.next(*p,h,n+1,true,1).count==0); ++invalid;
    check(c.next(*p,n,n,true,1).count==0); ++invalid;
    auto b=c.next(*p,h,n,true,1); check(b.count==1 && b.global==(t%4==3));
    auto v=b.lanes[0]; check(v<n && v!=h);
    if(b.global){check(!global_seen[v]);global_seen[v]=true;} ++batches;
   }
   for(size_t v=0;v<n;++v)check(global_seen[v]==(v!=h));
   for(size_t budget:{size_t(1),size_t(2),size_t(63),std::numeric_limits<size_t>::max()}){
    for(int t=0;t<4;++t){auto b=c.next(*p,h,n,true,budget);check(b.count==std::min({n-1,budget,size_t(63)}));std::set<size_t> seen;for(size_t j=0;j<b.count;++j)check(b.lanes[j]<n && b.lanes[j]!=h && seen.insert(b.lanes[j]).second);++batches;}
   }
  }
 }
 std::cout<<"PASS permutations="<<permutations<<" batches="<<batches<<" rejected_probes="<<invalid<<"\n";
}
int main(){
    audit_mixed_topology();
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
