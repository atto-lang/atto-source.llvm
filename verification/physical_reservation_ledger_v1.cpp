#include "PhysicalReservationLedgerV1.hpp"
#include <cassert>
#include <cstdio>
#include <thread>
#include <barrier>
#include <limits>
#include <type_traits>
using atto_reservation_v1::Ledger;
int main(){
    static_assert(!std::is_copy_constructible_v<Ledger<2>::Receipt>);
    static_assert(!std::is_move_assignable_v<Ledger<2>::Receipt>);
    unsigned cases=0,admitted=0,denied=0;
    for(unsigned cap=1;cap<=16;++cap)for(unsigned a=1;a<=cap;++a)for(unsigned b=1;b<=17;++b){
        Ledger<2> l(cap),foreign(cap);
        auto r=l.reserve(a);assert(r&&l.used()==a);
        auto t=l.reserve(b);
        assert(bool(t)==(b<=cap-a));
        if(t){assert(l.used()==a+b);assert(l.acknowledge_reclaim(*t));assert(!l.acknowledge_reclaim(*t));++admitted;}
        else{assert(l.used()==a);++denied;}
        assert(!foreign.acknowledge_reclaim(*r)&&foreign.used()==0);
        auto moved=std::move(*r);assert(!l.acknowledge_reclaim(*r));
        assert(l.acknowledge_reclaim(moved));assert(!l.acknowledge_reclaim(moved));assert(l.used()==0);
        ++cases;
    }
    assert(cases==2312&&admitted==680&&denied==1632);
    {
        Ledger<1> l(std::numeric_limits<std::uint64_t>::max());
        assert(!l.reserve(0));auto r=l.reserve(std::numeric_limits<std::uint64_t>::max());
        assert(r&&!l.reserve(1));assert(l.acknowledge_reclaim(*r));assert(l.used()==0);
    }
    for(unsigned i=0;i<64;++i){
        Ledger<2> l(7);std::barrier sync(2);bool results[2]{};
        auto worker=[&](unsigned index){auto r=l.reserve(4);results[index]=bool(r);sync.arrive_and_wait();if(r)assert(l.acknowledge_reclaim(*r));};
        std::thread a(worker,0),b(worker,1);a.join();b.join();assert(results[0]!=results[1]&&l.used()==0);
    }
    std::printf("PHYSICAL_LEDGER_PASS cases=%u admitted=%u denied=%u contention=64\n",cases,admitted,denied);
}
