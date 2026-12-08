#include "../src/main/cpp/oreslang/runtime/PhysicalReservationLedgerV1.hpp"
#include <array>
#include <cassert>
#include <iostream>
int main(){
 using L=atto_reservation_v1::Ledger<2>;using U=std::uint64_t;using Wide=__uint128_t;
 constexpr U h=U{1}<<63,m=std::numeric_limits<U>::max();
 constexpr std::array<U,8> v{0,1,2,h-1,h,h+1,m-1,m};
 unsigned cases=0,admit=0,deny=0;
 for(U cap:v)for(unsigned a=1;a<v.size();++a)for(unsigned b=1;b<v.size();++b)for(unsigned order=0;order<2;++order){
  L l(cap);Wide used=0;std::array<std::optional<L::Receipt>,2> receipts;std::array<U,2> sizes{v[a],v[b]};
  for(unsigned i=0;i<2;++i){
   U n=sizes[i];bool expected=used+Wide(n)<=Wide(cap);
   auto r=l.reserve(n);assert(r.has_value()==expected);
   if(r){used+=n;receipts[i].emplace(std::move(*r));++admit;}else ++deny;
   assert(Wide(l.used())==used);
  }
  for(unsigned i:{order,1-order})if(receipts[i]){
   assert(l.acknowledge_reclaim(*receipts[i]));used-=sizes[i];
   assert(!l.acknowledge_reclaim(*receipts[i]));assert(Wide(l.used())==used);
  }
  assert(l.used()==0);++cases;
 }
 assert(cases==784&&admit==622&&deny==946);
 std::cout<<"LEDGER_U64_PASS cases=784 admits=622 denies=946\n";
}
