// Actual trusted host ledger, driven by the shared independent BigInt oracle.
#include "MultiPoolReservationLedgerV1.hpp"
#include <array>
#include <cstdlib>
#include <iostream>
#include <optional>
using L=atto_multi_pool_v1::Ledger<2,2>;
static void need(bool ok){if(!ok)std::abort();}
int main(){
 unsigned histories=0,steps=0;
 char type;
 while(std::cin>>type){
  need(type=='B');L::Counts cap{};need(bool(std::cin>>cap[0]>>cap[1]));
  L l(cap),foreign(cap);std::array<std::optional<L::Receipt>,32> receipts;
  for(unsigned k=0;k<32;k++){
   unsigned index,mask,id,ok;L::Counts a{},expected{};
   need(bool(std::cin>>type>>index>>mask>>a[0]>>a[1]>>id>>ok>>expected[0]>>expected[1]));
   need(index==k&&mask<=3&&id<32&&ok<=1);bool actual=false;
   if(type=='R'){
    L::Request request{};for(unsigned p=0;p<2;p++)if(mask&(1u<<p))request[p]=a[p];
    auto r=l.reserve(request);actual=r.has_value();if(r)receipts[k].emplace(std::move(*r));
   }else if(type=='A'||type=='F'){
    if(receipts[id])actual=(type=='A'?l:foreign).acknowledge_reclaim(*receipts[id]);
   }else need(false);
   need(actual==bool(ok)&&l.used()==expected&&foreign.used()==L::Counts{});steps++;
  }
  histories++;
 }
 need(std::cin.eof()&&histories==2048&&steps==65536);
 std::cout<<"FULLWIDTH_LEDGER_PASS histories="<<histories<<" steps="<<steps<<'\n';
}
