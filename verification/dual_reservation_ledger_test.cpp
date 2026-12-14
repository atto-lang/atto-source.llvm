#include "PhysicalReservationLedgerV1.hpp"
#include <barrier>
#include <iostream>
#include <stdexcept>
#include <thread>
using atto_reservation_v1::Ledger;
static void require(bool b){if(!b)throw std::runtime_error("dual ledger mismatch");}
int main(){
    std::size_t cases=0,admitted=0;
    for(unsigned cap=1;cap<=6;++cap)for(unsigned phys=1;phys<=8;++phys)
      for(unsigned a=1;a<=4;++a)for(unsigned p=a;p<=5;++p)
        for(unsigned b=1;b<=4;++b)for(unsigned q=b;q<=5;++q){
          Ledger<2> l(cap,phys);auto r=l.reserve(a,p);bool first=a<=cap&&p<=phys;
          require(bool(r)==first);
          auto s=l.reserve(b,q);bool second=b<=cap-(first?a:0)&&q<=phys-(first?p:0);
          require(bool(s)==second);auto u=l.usage();require(u.charged==(first?a:0)+(second?b:0)&&u.reserved==(first?p:0)+(second?q:0));
          if(r){require(l.acknowledge_reclaim(*r)&&!l.acknowledge_reclaim(*r));++admitted;}
          if(s){require(l.acknowledge_reclaim(*s)&&!l.acknowledge_reclaim(*s));++admitted;}
          u=l.usage();require(u.charged==0&&u.reserved==0);++cases;
        }
    for(unsigned k=0;k<64;++k)for(bool charge_binds:{false,true}){
      Ledger<2> l(charge_binds?3:4,charge_binds?4:5);std::barrier sync(2);bool result[2]{};
      auto worker=[&](unsigned i){auto r=charge_binds?l.reserve(2,2):l.reserve(1,3);result[i]=bool(r);sync.arrive_and_wait();if(r)require(l.acknowledge_reclaim(*r));};
      std::thread a(worker,0),b(worker,1);a.join();b.join();require(result[0]!=result[1]);auto u=l.usage();require(!u.charged&&!u.reserved);
    }
    for(unsigned k=0;k<64;++k){Ledger<1> l(4,8);auto r=l.reserve(3,7);require(bool(r));bool results[2]{};std::barrier sync(2);auto ack=[&](unsigned i){sync.arrive_and_wait();results[i]=l.acknowledge_reclaim(*r);};std::thread a(ack,0),b(ack,1);a.join();b.join();require(results[0]!=results[1]);auto next=l.reserve(3,7);require(bool(next)&&!l.acknowledge_reclaim(*r));require(l.acknowledge_reclaim(*next));}
    const auto max=std::numeric_limits<std::uint64_t>::max();Ledger<2> l(max,max),foreign(max,max);require(!l.reserve(0,1)&&!l.reserve(2,1));auto r=l.reserve(max-1,max);require(bool(r)&&!l.reserve(1,1)&&!foreign.acknowledge_reclaim(*r));auto moved=std::move(*r);require(!l.acknowledge_reclaim(*r)&&l.acknowledge_reclaim(moved));auto u=l.usage();require(!u.charged&&!u.reserved);
    require(cases==9408);std::cout<<"DUAL_LEDGER_PASS cases="<<cases<<" admitted="<<admitted<<" contention=128 duplicate_races=64\n";
}
