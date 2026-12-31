#include "CbcInFlightCleanupV1.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
using namespace atto_cbc_v1;
using namespace std::chrono_literals;
static void need(bool b){if(!b)std::abort();}
struct Obj;
using Reg=InFlightCleanup<Obj,1,2>;
struct Context {std::atomic<unsigned> calls{0};std::latch* entered=nullptr;std::latch* release=nullptr;};
struct Obj {Context& c;~Obj() noexcept {if(c.entered){c.entered->count_down();c.release->wait();}++c.calls;}};
static Reg::Owners make(Context& c,bool live){Reg::Owners a{};if(live)a[0].reset(new Obj{c});return a;}
static void check(Reg& r,bool closed,unsigned occupied,unsigned flight,unsigned pending){auto s=r.status();need(s.closed==closed&&s.occupied==occupied&&s.inflight==flight&&s.pending==pending);}
int main(){
    using W=Reg::DrainWait;using T=Reg::Tick;
    unsigned cases=0,calls=0;
    // Deterministic past-deadline checks before and after every retirement.
    for(unsigned mask=0;mask<4;++mask)for(unsigned first=0;first<2;++first){
        Context a,b;Reg r;auto aa=make(a,mask&1),bb=make(b,mask&2);
        auto ha=r.admit({},aa),hb=r.admit({},bb);need(ha&&hb);
        auto initial=r.wait_until_drained(Reg::Clock::now());need(initial==W::not_closed);
        if(first)need(r.tick()==T::completed);
        need(r.close_admission());
        auto closed=r.wait_until_drained(Reg::Clock::now());need(closed==W::deadline_expired);
        std::printf("%u\t%u\t%d%d",mask,first,int(initial),int(closed));
        unsigned remaining=2-first;
        while(remaining){auto before=r.status();need(r.tick()==T::completed);--remaining;
            need(r.status().occupied==remaining);
            auto observed=r.wait_until_drained(Reg::Clock::now());need(observed==(remaining?W::deadline_expired:W::drained));
            std::printf("%d",int(observed));
            need(before.occupied==remaining+1);}
        check(r,true,0,0,0);need(a.calls==unsigned(bool(mask&1))&&b.calls==unsigned(bool(mask&2)));
        std::printf("\t%u\t%u\n",a.calls.load(),b.calls.load());++cases;calls+=a.calls+b.calls;
    }
    // A closed empty registry succeeds even at an elapsed deadline.
    {Reg r;need(r.close_admission());need(r.wait_until_drained(Reg::Clock::time_point::min())==W::drained);}
    // Two in-flight destructors, timeout must not release either obligation.
    for(unsigned mode=0;mode<4;++mode){
        Context a,b,extra;std::latch ea(1),eb(1),ra(1),rb(1);a.entered=&ea;a.release=&ra;b.entered=&eb;b.release=&rb;
        Reg r;auto aa=make(a,true),bb=make(b,true),cc=make(extra,true);auto ha=r.admit({},aa),hb=r.admit({},bb);need(ha&&hb);
        T ta=T::idle,tb=T::idle;std::thread x([&]{ta=r.tick();});ea.wait();std::thread y([&]{tb=r.tick();});eb.wait();
        need(r.close_admission());check(r,true,2,2,2);
        need(r.wait_until_drained(Reg::Clock::now()+2ms)==W::deadline_expired);check(r,true,2,2,2);
        need(!r.admit({},cc)&&cc[0]);if(mode&1)need(r.request_cancel(*ha));if(mode&2)need(r.request_cancel(*hb));
        // Multiple waiters must observe final drainage, not first commit.
        std::latch ready(2);std::atomic<unsigned> done{0};
        auto waiter=[&]{ready.count_down();need(r.wait_until_drained(Reg::Clock::now()+30s)==W::drained);++done;};
        std::thread w1(waiter),w2(waiter);ready.wait();
        ra.count_down();x.join();check(r,true,1,1,1);need(done==0);
        need(r.wait_until_drained(Reg::Clock::now())==W::deadline_expired);
        rb.count_down();y.join();w1.join();w2.join();check(r,true,0,0,0);need(done==2);
        need(ta==((mode&1)?T::cancelled:T::completed)&&tb==((mode&2)?T::cancelled:T::completed));need(a.calls==1&&b.calls==1);
    }
    std::fprintf(stderr,"CBC_DEADLINE_PASS serial=%u calls=%u concurrent=4 waiters=8 controls=1\n",cases,calls);
}
