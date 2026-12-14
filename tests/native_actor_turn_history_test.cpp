#include "oreslang/runtime/NativeActorTurnCredits.hpp"
using Gate=oreslang::runtime::NativeActorTurnCredits;
static auto active(const Gate& g){return g.in_flight();}
static bool retired(const Gate& g){return g.is_retired();}
#include <array>
#include <optional>
#include <vector>
#include <stdexcept>
#include <iostream>
#include <cstdint>

// Independent sequential history oracle for the actual host API.
// Does not inspect ticket encoding or assume a slot allocation order.
struct Census {
  std::uint64_t histories=0, steps=0, admits=0, denies=0, releases=0, stale=0, foreign=0, recycles=0;
};
static void require(bool ok) {
  if (!ok) throw std::runtime_error("native turn history refinement mismatch");
}
struct Issued { Gate::Claim claim; unsigned owner; bool live; };
static void replay(std::size_t capacity,const std::vector<unsigned>& ops,Census& c) {
  std::array<std::optional<Gate>,2> gates;
  std::array<bool,2> sealed{};
  for(auto& g:gates)g.emplace(capacity);
  std::vector<Issued> history;
  auto count=[&](unsigned i) { std::size_t n=0;for(const auto& r:history)if(r.owner==i&&r.live)++n;return n; };
  for(auto op:ops) {
    if(op<2) {
      const unsigned i=op; const bool ok=!sealed[i]&&count(i)<capacity;
      auto r=gates[i]->try_acquire();require(r.has_value()==ok);
      if(r){history.push_back({*r,i,true});++c.admits;}else ++c.denies;
    } else if(op<6) {
      const unsigned i=(op-2)/2;
      if(!history.empty()) {
        auto& r=history[(op&1)?history.size()-1:0];
        const bool ok=r.owner==i&&r.live;
        require(gates[i]->release(r.claim)==ok);
        if(ok){r.live=false;++c.releases;}
        else {if(r.owner!=i)++c.foreign;if(!r.live)++c.stale;}
      }
    } else if(op<8) {
      const unsigned i=op-6;gates[i]->retire();sealed[i]=true;
    } else {
      const unsigned i=op-8;
      if(sealed[i]&&count(i)==0) {
        const auto* address=&*gates[i];
        require(gates[i]->quiescent());
        gates[i].reset();gates[i].emplace(capacity);
        require(&*gates[i]==address);sealed[i]=false;++c.recycles;
      }
    }
    for(unsigned i=0;i<2;++i) {
      require(active(*gates[i])==count(i));
      require(retired(*gates[i])==sealed[i]);
      require(gates[i]->quiescent()==(sealed[i]&&count(i)==0));
    }
    ++c.steps;
  }
  // All remaining actual issued claims must settle once, including after seal.
  for(auto& r:history)if(r.live){require(gates[r.owner]->release(r.claim));r.live=false;}
  for(auto& g:gates){g->retire();require(g->quiescent());}
  ++c.histories;
}
int main(){
  Census c;
  for(std::size_t capacity=1;capacity<=3;++capacity){
    for(unsigned word=0;word<100000;++word){
      std::vector<unsigned> ops(5);auto n=word;
      for(auto& op:ops){op=n%10;n/=10;}
      replay(capacity,ops,c);
    }
    // Longer same-address ABA, issued foreign, and reissued slot controls.
    replay(capacity,{0,2,6,8,0,2,3},c);
    replay(capacity,{0,1,4,2,5,6,7,8,9},c);
    replay(capacity,{0,2,0,2,3},c);
  }
  require(c.histories==300009&&c.steps==1500063);
  require(c.admits&&c.denies&&c.releases&&c.stale&&c.foreign&&c.recycles);
  std::cout<<"TURN_ISSUED_HISTORY_PASS HOST_ONLY histories="<<c.histories<<" steps="<<c.steps
           <<" admits="<<c.admits<<" denies="<<c.denies<<" releases="<<c.releases
           <<" stale="<<c.stale<<" foreign="<<c.foreign<<" recycles="<<c.recycles<<'\n';
}
