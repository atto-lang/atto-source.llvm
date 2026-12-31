#include "CbcInFlightCleanupV1.hpp"
#include "MultiPoolScopedAllocationV1.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
using namespace atto_cbc_v1;
using namespace atto_multi_pool_v1;
using L=Ledger<2,4>;
using C=L::Counts;
static void need(bool ok){if(!ok)std::abort();}
struct Backing {
    unsigned block=0;
    std::latch* entered=nullptr;
    std::latch* resume=nullptr;
    std::atomic<unsigned> released{0};
    void* allocate(std::size_t n) noexcept{return std::malloc(n);}
    void release(void* p) noexcept {
        if(released.load()+1==block){entered->count_down();resume->wait();}
        std::free(p);++released;
    }
};
using A=ScopedAllocation<2,4,Backing>;
using R=InFlightCleanup<A,1,2>;
static R::Owners make(L& l,Backing& b,C n){R::Owners a{};a[0]=std::make_unique<A>(l,b,L::Request{n[0],n[1]});need(a[0]->valid());return a;}
static C add(C a,C b){return {a[0]+b[0],a[1]+b[1]};}
static void emit(C a){std::printf("\t%llu,%llu",static_cast<unsigned long long>(a[0]),static_cast<unsigned long long>(a[1]));}
int main(){
    unsigned cases=0,freed=0;
    for(unsigned x=1;x<=4;++x)for(unsigned block=1;block<=2;++block)for(unsigned cancel=0;cancel<4;++cancel){
        const C ac{2*x,3*x},bc{5*x,7*x},peer{11,13};const C cap=add(add(ac,bc),peer);
        L l(cap);auto base=l.reserve({peer[0],peer[1]});need(base.has_value());
        std::latch entered(1),resume(1);Backing a{block,&entered,&resume},b;
        R r;auto aa=make(l,a,ac),bb=make(l,b,bc);auto ha=r.admit({},aa),hb=r.admit({},bb);need(ha&&hb&&!aa[0]&&!bb[0]);
        need(l.used()==cap);std::printf("%u\t%u\t%u",x,block,cancel);emit(l.used());
        R::Tick result=R::Tick::idle;std::thread worker([&]{result=r.tick();});entered.wait();
        need(a.released==block-1);need(l.used()==cap);emit(l.used());
        need(!l.reserve({1,std::nullopt})&&!l.reserve({std::nullopt,1}));
        need(r.close_admission());need(r.wait_until_drained(R::Clock::now())==R::DrainWait::deadline_expired);
        if(cancel&1)need(r.request_cancel(*ha));
        if(cancel&2)need(r.request_cancel(*hb));
        need(r.tick()==((cancel&2)?R::Tick::cancelled:R::Tick::completed));need(b.released==2);
        need(l.used()==add(ac,peer));emit(l.used());
        auto replacement=l.reserve({bc[0],bc[1]});need(replacement.has_value());need(l.used()==cap);
        need(!l.reserve({1,std::nullopt})&&!l.reserve({std::nullopt,1}));
        need(r.wait_until_drained(R::Clock::now())==R::DrainWait::deadline_expired);need(l.used()==cap);emit(l.used());
        resume.count_down();worker.join();need(result==((cancel&1)?R::Tick::cancelled:R::Tick::completed));need(a.released==2);
        need(l.used()==add(peer,bc));emit(l.used());need(r.wait_until_drained(R::Clock::now())==R::DrainWait::drained);
        need(l.acknowledge_reclaim(*replacement)&&l.used()==peer);need(l.acknowledge_reclaim(*base)&&l.used()==C{});emit(l.used());std::putchar('\n');
        ++cases;freed+=a.released+b.released;
    }
    // Rejected graph and closed admission cannot transfer or refund caller owners.
    {L l({2,3});Backing b;R r;auto a=make(l,b,{2,3});R::Graph bad;bad.needs[0]=1;
     need(!r.admit(bad,a)&&a[0]&&l.used()==C{2,3});need(r.close_admission());need(!r.admit({},a)&&a[0]&&l.used()==C{2,3});
     a[0].reset();need(b.released==2&&l.used()==C{});}
    std::fprintf(stderr,"CBC_ACCOUNTING_PASS cases=%u physical_releases=%u controls=1\n",cases,freed);
}
