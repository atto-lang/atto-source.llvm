#include "CbcInFlightCleanupV1.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
using namespace atto_cbc_v1;
static void need(bool b){if(!b)std::abort();}
struct Obj;
using Reg=InFlightCleanup<Obj,2,2>;
struct Context {std::atomic<unsigned> live{0},calls{0};unsigned block_at=0;std::latch* entered=nullptr;std::latch* release=nullptr;};
struct Obj {Context& c;unsigned u;~Obj() noexcept {
    need(c.live.load()&(1u<<u));if(u==0)need(c.live.load()&2);
    if(c.entered&&u==c.block_at){c.entered->count_down();c.release->wait();}
    need(c.live.fetch_and(~(1u<<u))&(1u<<u));++c.calls;
}};
static Reg::Owners make(Context& c,unsigned n){Reg::Owners a{};c.live=n==2?3:2;if(n==2)a[0].reset(new Obj{c,0});a[1].reset(new Obj{c,1});return a;}
int main(){
    // Vary cancellation while a real destructor is blocked on a peer thread.
    // The peer must be able to cancel and advance another slot before release.
    for(unsigned mode=0;mode<4;++mode)for(unsigned rep=0;rep<64;++rep){
        Context a,b,extra;std::latch entered(1),release(1);a.entered=&entered;a.release=&release;
        Reg r;Reg::Graph g;g.needs[0]=2;
        auto aa=make(a,2),bb=make(b,1),cc=make(extra,1);
        auto ha=r.admit(g,aa),hb=r.admit(g,bb);need(ha&&hb&&!aa[0]&&!bb[1]);
        Reg::Tick first=Reg::Tick::idle;std::thread t([&]{first=r.tick();});entered.wait();
        need(a.live==3&&a.calls==0);need(!r.admit(g,cc)&&cc[1]);
        if(mode&1){need(r.request_cancel(*ha));need(!r.request_cancel(*ha));}
        if(mode&2)need(r.request_cancel(*hb));
        auto peer=r.tick();need(peer==((mode&2)?Reg::Tick::cancelled:Reg::Tick::completed)&&b.calls==1);
        need(r.tick()==Reg::Tick::busy&&a.calls==0);
        need(!r.request_cancel(*hb));auto fresh=r.admit(g,cc);need(fresh&&fresh->slot()==hb->slot());
        need(!r.request_cancel(*hb)&&r.tick()==Reg::Tick::completed&&extra.calls==1);
        release.count_down();t.join();need(first==Reg::Tick::paused&&a.calls==1&&a.live==2);
        auto terminal=r.tick();need(terminal==((mode&1)?Reg::Tick::cancelled:Reg::Tick::completed));
        need(a.calls==2&&a.live==0&&!r.request_cancel(*ha)&&r.tick()==Reg::Tick::idle);
        std::printf("%u\t%u\t%d\t%d\t%u\t%u\t%u\n",mode,rep,peer==Reg::Tick::cancelled,terminal==Reg::Tick::cancelled,a.calls.load(),b.calls.load(),extra.calls.load());
    }
    // Destruction drains admitted but unadvanced owners in dependency order.
    {Context a;{Reg r;Reg::Graph g;g.needs[0]=2;auto aa=make(a,2);need(r.admit(g,aa).has_value());}need(a.calls==2&&a.live==0);}
    // Rejected graph retains ownership. Clean it explicitly in dependency order.
    {Context a;Reg r;Reg::Graph g;g.needs[0]=1;auto aa=make(a,2);need(!r.admit(g,aa)&&aa[0]&&aa[1]);aa[0].reset();aa[1].reset();need(a.calls==2);}
    // Both slots in-flight simultaneously, cancellation of final callbacks,
    // and no reuse before either callback commits.
    for(unsigned mode=0;mode<4;++mode){
        Context a,b,c;std::latch ea(1),eb(1),ra(1),rb(1);
        a.block_at=b.block_at=1;a.entered=&ea;b.entered=&eb;a.release=&ra;b.release=&rb;
        Reg r;auto aa=make(a,1),bb=make(b,1),cc=make(c,1);
        auto ha=r.admit({},aa),hb=r.admit({},bb);need(ha&&hb);
        Reg::Tick ta=Reg::Tick::idle,tb=Reg::Tick::idle;
        std::thread x([&]{ta=r.tick();});ea.wait();
        std::thread y([&]{tb=r.tick();});eb.wait();
        need(r.tick()==Reg::Tick::busy&&!r.admit({},cc)&&cc[1]);
        if(mode&1)need(r.request_cancel(*ha));
        if(mode&2)need(r.request_cancel(*hb));
        need(a.calls==0&&b.calls==0);
        ra.count_down();x.join();need(ta==((mode&1)?Reg::Tick::cancelled:Reg::Tick::completed));
        auto hc=r.admit({},cc);need(hc&&hc->slot()==ha->slot()&&!r.request_cancel(*ha));
        need(r.tick()==Reg::Tick::completed&&c.calls==1&&b.calls==0);
        rb.count_down();y.join();need(tb==((mode&2)?Reg::Tick::cancelled:Reg::Tick::completed));
        need(a.calls==1&&b.calls==1&&r.tick()==Reg::Tick::idle);
    }
    // Identical memory address, slot and generation across registry lifetimes.
    {alignas(Reg) std::byte storage[sizeof(Reg)];Context a,b;
     auto* r=::new(storage) Reg;auto aa=make(a,1);auto old=r->admit({},aa);need(old.has_value());r->~Reg();need(a.calls==1);
     r=::new(storage) Reg;auto bb=make(b,1);auto fresh=r->admit({},bb);need(fresh&&fresh->slot()==old->slot());
     need(!r->request_cancel(*old)&&r->request_cancel(*fresh)&&r->tick()==Reg::Tick::cancelled);r->~Reg();need(b.calls==1);}
    std::fprintf(stderr,"CBC_INFLIGHT_PASS races=256 callbacks=1024 replacement=256 controls=7\n");
}
