#include "MultiPoolReservationLedgerV1.hpp"
#include <array>
#include <atomic>
#include <barrier>
#include <iostream>
#include <thread>
#include <vector>
#include <cstdlib>
using L=atto_multi_pool_v1::Ledger<2,2>;
struct Event{unsigned start=0,end=0,ok=0;std::uint64_t x=0,y=0;};
int main(){
 for(unsigned r=0;r<192;++r){
  L a({8,8}),b({8,8});
  auto old=a.reserve({1,0}),peer=a.reserve({0,2}),foreign=b.reserve({3,0}),foreignPeer=b.reserve({0,4});
  if(!old||!peer||!foreign||!foreignPeer)std::abort();
  std::array<Event,5> ev{};
  std::atomic<unsigned> clock{0};
  int pre=r%3==1?0:r%3==2?3:-1;
  std::barrier gate(pre<0?5:4);
  auto call=[&](int op,bool concurrent){
   auto& e=ev[op];e.start=++clock;
   if(concurrent)gate.arrive_and_wait();
   if(op<2)e.ok=a.acknowledge_reclaim(*old);
   else if(op==2)e.ok=b.acknowledge_reclaim(*old);
   else if(op==3)e.ok=a.reserve({2,1}).has_value();
   else{auto s=a.used();e.ok=1;e.x=s[0];e.y=s[1];}
   e.end=++clock;
  };
  if(pre>=0)call(pre,false);
  std::vector<std::thread> threads;
  for(int i=0;i<5;++i)if(i!=pre)threads.emplace_back(call,i,true);
  for(auto& t:threads)t.join();
  for(int i=0;i<5;++i){auto e=ev[i];std::cout<<r<<' '<<i<<' '<<e.start<<' '<<e.end<<' '<<e.ok<<' '<<e.x<<' '<<e.y<<'\n';}
  auto x=a.used(),y=b.used();std::cout<<"F "<<r<<' '<<x[0]<<' '<<x[1]<<' '<<y[0]<<' '<<y[1]<<'\n';
 }
}
