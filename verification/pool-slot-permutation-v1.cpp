#include "MultiPoolReservationLedgerV1.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <iostream>
#include <optional>
using U=std::uint64_t;
unsigned cases=0,denied=0,stale=0,foreign_count=0;
template<std::size_t S> void run(){
 using L=atto_multi_pool_v1::Ledger<3,S>;
 std::array<unsigned,3> order{0,1,2};
 do{for(unsigned mask=0;mask<64;mask++){
  L l({2,2,2}),foreign({2,2,2});
  typename L::Counts expected{};
  std::array<std::optional<typename L::Receipt>,3> handles{};
  unsigned occupied=0;
  for(auto i:order){
   U amount=(mask>>(2*i))&3;typename L::Request req{};req[i]=amount;
   bool fit=amount<=2&&occupied<S;auto result=l.reserve(req);
   assert(result.has_value()==fit);
   if(fit){handles[i].emplace(std::move(*result));++occupied;expected[i]=amount;assert(!foreign.acknowledge_reclaim(*handles[i]));++foreign_count;}
   else ++denied;
   assert(l.used()==expected);assert(foreign.used()==typename L::Counts{});
  }
  for(auto it=order.rbegin();it!=order.rend();++it)if(handles[*it]){assert(l.acknowledge_reclaim(*handles[*it]));expected[*it]=0;assert(l.used()==expected);}
  auto next=l.reserve({2,2,2});assert(next);const typename L::Counts full{2,2,2};
  for(auto& h:handles)if(h){assert(!l.acknowledge_reclaim(*h));++stale;assert(l.used()==full);}
  assert(l.acknowledge_reclaim(*next));assert(l.used()==typename L::Counts{});++cases;
 }}while(std::next_permutation(order.begin(),order.end()));
}
int main(){run<1>();run<2>();run<3>();assert(cases==1152&&denied>0&&stale>0&&foreign_count==stale);
std::cout<<"POOL_SLOT_PERMUTATION_PASS cases="<<cases<<" denied="<<denied<<" stale="<<stale<<" foreign="<<foreign_count<<'\n';}
