#include "../src/main/cpp/oreslang/runtime/PhysicalReservationLedgerV1.hpp"
#include <array>
#include <cassert>
#include <iostream>
int main(){
 using L=atto_reservation_v1::Ledger<2>;
 unsigned admits=0,denies=0,refunds=0,empty=0;
 for(unsigned cap=0;cap<=8;++cap)for(unsigned trace=0;trace<3125;++trace){
  L l(cap),foreign(cap);
  std::array<std::optional<L::Receipt>,2> slots;
  std::array<unsigned,2> model{};
  unsigned q=trace;
  for(unsigned j=0;j<5;++j){
   unsigned op=q%5;q/=5;
   if(op<3){
    unsigned n=1u<<op,i=model[0]==0?0:model[1]==0?1:2;
    bool expected=i<2&&n<=cap-model[0]-model[1];
    auto r=l.reserve(n);assert(r.has_value()==expected);
    if(expected){assert(!foreign.acknowledge_reclaim(*r));assert(foreign.used()==0);slots[i].emplace(std::move(*r));model[i]=n;++admits;}
    else ++denies;
   }else{
    unsigned i=op-3;
    if(slots[i]){assert(l.acknowledge_reclaim(*slots[i]));assert(!l.acknowledge_reclaim(*slots[i]));slots[i].reset();model[i]=0;++refunds;}
    else{assert(model[i]==0);++empty;}
   }
   assert(l.used()==model[0]+model[1]);
  }
  for(auto& r:slots)if(r)assert(l.acknowledge_reclaim(*r));
  assert(l.used()==0);
 }
 assert(admits==43613&&denies==40762&&refunds==16651&&empty==39599);
 std::cout<<"COMMON_LEDGER_PASS traces=28125 steps=140625 admits=43613 denies=40762 refunds=16651 empty=39599\n";
}
