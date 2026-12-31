#include "CbcInFlightCleanupV1.hpp"
#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
using namespace atto_cbc_v1;
static void need(bool b){if(!b)std::abort();}
struct Obj;
using Reg=InFlightCleanup<Obj,2,2>;
struct Context {std::atomic<unsigned> live{0},calls{0};std::latch* entered=nullptr;std::latch* release=nullptr;};
struct Obj {Context& c;unsigned u;~Obj() noexcept {
    need(c.live.load()&(1u<<u));if(u==0)need(c.live.load()&2);
    if(c.entered){c.entered->count_down();c.release->wait();}
    need(c.live.fetch_and(~(1u<<u))&(1u<<u));++c.calls;
}};
static Reg::Owners make(Context& c,unsigned n){Reg::Owners a{};c.live=n==2?3:n==1?2:0;if(n==2)a[0].reset(new Obj{c,0});if(n)a[1].reset(new Obj{c,1});return a;}
static void state(Reg& r,bool closed,unsigned occupied,unsigned flight,unsigned pending){auto s=r.status();need(s.closed==closed&&s.occupied==occupied&&s.inflight==flight&&s.pending==pending);}
static char code(Reg::Tick t){switch(t){case Reg::Tick::idle:return 'I';case Reg::Tick::busy:return 'B';case Reg::Tick::paused:return 'P';case Reg::Tick::completed:return 'D';case Reg::Tick::cancelled:return 'C';}std::abort();}
int main(){
    unsigned cases=0,calls=0,cancels=0;
    for(unsigned na=0;na<=2;++na)for(unsigned nb=0;nb<=2;++nb)
    for(unsigned close=0;close<4;++close)for(unsigned cancel=0;cancel<5;++cancel)for(unsigned target=0;target<2;++target){
        Context a,b,extra;Reg r;Reg::Graph g;g.needs[0]=2;
        auto aa=make(a,na),bb=make(b,nb),cc=make(extra,1);auto ha=r.admit(g,aa),hb=r.admit(g,bb);need(ha&&hb);
        state(r,false,2,0,na+nb);bool accepted=false;
        std::printf("%u\t%u\t%u\t%u\t%u\t",na,nb,close,cancel,target);
        for(unsigned step=0;step<6;++step){
            if(step==close){need(r.close_admission()&&!r.close_admission());need(!r.admit(g,cc)&&cc[1]);}
            if(step==cancel){accepted=r.request_cancel(target?*hb:*ha);if(accepted){++cancels;need(!r.request_cancel(target?*hb:*ha));}}
            std::putchar(code(r.tick()));
            auto s=r.status();need(s.closed==(step>=close)&&s.inflight==0&&s.pending==na+nb-a.calls-b.calls);
            if(step>=close)need(!r.admit(g,cc)&&cc[1]);
        }
        state(r,true,0,0,0);need(a.calls==na&&b.calls==nb&&!r.request_cancel(*ha)&&!r.request_cancel(*hb));
        std::printf("\t%d\n",accepted);++cases;calls+=na+nb;
    }
    unsigned races=0;
    for(unsigned i=0;i<128;++i){
        Context c;Reg r;auto a=make(c,1);std::optional<Reg::Handle> h;std::barrier start(2);
        std::thread worker([&]{start.arrive_and_wait();h=r.admit({},a);});
        start.arrive_and_wait();need(r.close_admission());worker.join();
        state(r,true,h?1:0,0,h?1:0);need(bool(a[1])!=h.has_value());
        need(r.tick()==(h?Reg::Tick::completed:Reg::Tick::idle));
        state(r,true,0,0,0);need(c.calls==(h?1:0));++races;
    }
    for(unsigned mode=0;mode<4;++mode){
        Context a,b,c;std::latch ea(1),eb(1),ra(1),rb(1);a.entered=&ea;a.release=&ra;b.entered=&eb;b.release=&rb;
        Reg r;auto aa=make(a,1),bb=make(b,1),cc=make(c,1);auto ha=r.admit({},aa),hb=r.admit({},bb);need(ha&&hb);
        Reg::Tick ta=Reg::Tick::idle,tb=Reg::Tick::idle;
        std::thread x([&]{ta=r.tick();});ea.wait();std::thread y([&]{tb=r.tick();});eb.wait();
        need(r.close_admission());state(r,true,2,2,2);need(r.tick()==Reg::Tick::busy&&!r.admit({},cc)&&cc[1]);
        if(mode&1)need(r.request_cancel(*ha));
        if(mode&2)need(r.request_cancel(*hb));
        ra.count_down();x.join();state(r,true,1,1,1);need(ta==((mode&1)?Reg::Tick::cancelled:Reg::Tick::completed));
        need(!r.admit({},cc)&&cc[1]&&!r.request_cancel(*ha));rb.count_down();y.join();
        need(tb==((mode&2)?Reg::Tick::cancelled:Reg::Tick::completed));state(r,true,0,0,0);need(r.tick()==Reg::Tick::idle);
    }
    // A closed registry still owns outstanding work when its scope exits.
    {Context a;{Reg r;auto aa=make(a,2);Reg::Graph g;g.needs[0]=2;need(r.admit(g,aa).has_value());need(r.close_admission());need(r.tick()==Reg::Tick::paused);}need(a.calls==2);}
    std::fprintf(stderr,"CBC_SHUTDOWN_PASS cases=%u callbacks=%u cancelled=%u races=%u controls=5\n",cases,calls,cancels,races);
}
