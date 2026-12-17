#include "PhysicalReservationLedgerV1.hpp"
#include <array>
#include <atomic>
#include <barrier>
#include <cassert>
#include <iostream>
#include <thread>
using L=atto_reservation_v1::Ledger<2>;
using U=std::uint64_t;using Wide=__uint128_t;
int main(){
 constexpr U h=U{1}<<63,m=std::numeric_limits<U>::max();
 constexpr std::array<U,8> v{0,1,2,h-1,h,h+1,m-1,m};
 using Pair=std::array<U,2>;
 constexpr std::array<Pair,9> pairs{{{1,1},{1,2},{2,h-1},{h-1,h},{h,h},{h,h+1},{1,m},{m,m},{h-1,m-1}}};
 unsigned cases=0,admits=0,denies=0,physical=0,charged=0;
 for(U cap:v)for(U backing:v)for(auto a:pairs)for(auto b:pairs)for(unsigned order=0;order<2;++order){
  L l(cap,backing),peer(cap,backing);std::array<std::optional<L::Receipt>,2> receipts;std::array<Pair,2> sizes{a,b};Wide u=0,p=0;
  auto check=[&]{auto x=l.usage();assert(Wide(x.charged)==u&&Wide(x.reserved)==p);auto q=peer.usage();assert(q.charged==0&&q.reserved==0);};
  for(unsigned i=0;i<2;++i){
   auto [x,y]=sizes[i];bool c=u+x<=cap,r=p+y<=backing;auto t=l.reserve(x,y);
   assert(t.has_value()==(c&&r));
   if(t){assert(!peer.acknowledge_reclaim(*t));receipts[i].emplace(std::move(*t));u+=x;p+=y;++admits;}
   else{++denies;physical+=c&&!r;charged+=!c&&r;}
   check();assert(!l.reserve(0,1));assert(!l.reserve(2,1));check();
  }
  for(unsigned i:{order,1-order})if(receipts[i]){
   assert(l.acknowledge_reclaim(*receipts[i]));assert(!l.acknowledge_reclaim(*receipts[i]));u-=sizes[i][0];p-=sizes[i][1];check();
  }
  assert(u==0&&p==0);++cases;
 }
 assert(cases==10368&&admits==5442&&denies==15294&&physical==6910&&charged==2710);
 std::cout<<"DUAL_U64_PASS cases=10368 admits=5442 denies=15294 physical_only=6910 charge_only=2710\n";
 for(unsigned round=0;round<64;++round){
  L l(10,7);std::barrier gate(3),hold(3);std::atomic<unsigned> accepted{0};
  auto worker=[&]{gate.arrive_and_wait();auto r=l.reserve(1,4);hold.arrive_and_wait();if(r){++accepted;assert(l.acknowledge_reclaim(*r));}};
  std::thread a(worker),b(worker);gate.arrive_and_wait();hold.arrive_and_wait();a.join();b.join();
  assert(accepted==1);auto x=l.usage();assert(x.charged==0&&x.reserved==0);
 }
 std::cout<<"BACKING_CONTENTION_PASS rounds=64\n";
}
