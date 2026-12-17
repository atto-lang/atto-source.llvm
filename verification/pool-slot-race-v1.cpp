#include "MultiPoolReservationLedgerV1.hpp"
#include <atomic>
#include <barrier>
#include <thread>
#include <array>
#include <cassert>
#include <iostream>
using L=atto_multi_pool_v1::Ledger<2,1>;
int main(){
 for(int k=0;k<128;k++){
  L l({2,2});auto old=l.reserve({1,1});assert(old);
  std::atomic<unsigned> clock{0};std::barrier gate(4);
  std::array<std::array<unsigned,4>,4> e{};
  std::array<std::optional<L::Receipt>,2> handles{};
  std::array<std::thread,4> threads;
  for(unsigned j=0;j<4;j++)threads[j]=std::thread([&,j]{
   gate.arrive_and_wait();e[j][0]=clock.fetch_add(1);
   if(j==0)e[j][2]=l.acknowledge_reclaim(*old);
   else if(j<3){L::Request req{};req[j-1]=2;auto r=l.reserve(req);e[j][2]=r.has_value();if(r)handles[j-1].emplace(std::move(*r));}
   else{auto v=l.used();e[j][2]=v[0];e[j][3]=v[1];}
   e[j][1]=clock.fetch_add(1);
  });
  for(auto& t:threads)t.join();
  auto end=l.used();assert(!l.acknowledge_reclaim(*old));assert(l.used()==end);
  for(auto& h:handles)if(h)assert(l.acknowledge_reclaim(*h));
  assert(l.used()==L::Counts{});
  for(unsigned j=0;j<4;j++)for(unsigned z=0;z<(j==3?4u:3u);z++)std::cout<<e[j][z]<<' ';
  std::cout<<end[0]<<' '<<end[1]<<'\n';
 }
}
