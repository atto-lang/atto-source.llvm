#include "BudgetedBacking.hpp"
#include <cassert>
#include <cstdio>
#include <barrier>
#include <thread>
using atto_reservation_v1::BudgetedBacking;
struct Probe {
    static inline std::size_t live=0, calls=0, frees=0;
    static inline bool fail=false;
    static void* allocate(std::size_t n) noexcept {
        ++calls; if(fail)return nullptr; auto* p=std::malloc(n); if(p){live+=n;static_cast<unsigned char*>(p)[0]=42;static_cast<unsigned char*>(p)[n-1]=42;}return p;
    }
    static void release(void* p,std::size_t n) noexcept {assert(p&&live>=n);assert(static_cast<unsigned char*>(p)[0]==42&&static_cast<unsigned char*>(p)[n-1]==42);std::free(p);live-=n;++frees;}
};
int main(){
    std::uint64_t cases=0, injected=0, denied=0;
    for(std::size_t cap=0;cap<=32;++cap)for(std::size_t a=1;a<=33;++a)for(std::size_t b=1;b<=33;++b){
        BudgetedBacking<2,Probe> l(cap),peer(cap);
        auto first=l.allocate(a);assert(bool(first)==(a<=cap));assert(l.used()==Probe::live);
        auto before=Probe::calls; Probe::fail=true;auto f=l.allocate(b);Probe::fail=false;assert(!f);assert(l.used()==Probe::live);if(b<=cap-l.used()){assert(Probe::calls==before+1);++injected;}else{assert(Probe::calls==before);++denied;}
        auto second=l.allocate(b);assert(bool(second)==(b<=cap-(first?a:0)));assert(l.used()==Probe::live);
        if(first){assert(!peer.release(*first));assert(l.release(*first));assert(!l.release(*first));auto next=l.allocate(1);if(next){assert(!l.release(*first));assert(l.release(*next));}}
        if(second)assert(l.release(*second));
        assert(l.used()==0&&Probe::live==0);++cases;
    }
    {BudgetedBacking<1,Probe> l(7);auto r=l.allocate(7);assert(r);assert(Probe::live==7);auto before=Probe::calls;assert(!l.allocate(1));assert(Probe::calls==before);}
    assert(Probe::live==0);
    for(int i=0;i<256;++i){BudgetedBacking<2> l(7);std::barrier sync(2);bool result[2]{};auto worker=[&](int k){auto h=l.allocate(4);result[k]=bool(h);sync.arrive_and_wait();if(h)assert(l.release(*h));};std::thread a(worker,0),b(worker,1);a.join();b.join();assert(result[0]!=result[1]&&l.used()==0);}
    std::printf("BACKING_LEDGER_PASS cases=%llu injected=%llu budget_denials=%llu contention=256 alloc_calls=%zu frees=%zu\n",(unsigned long long)cases,(unsigned long long)injected,(unsigned long long)denied,Probe::calls,Probe::frees);
}
