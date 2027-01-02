#include "CbcCleanupRegistryV1.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstdint>
using namespace atto_cbc_v1;
static void need(bool b){if(!b)std::abort();}
struct Context;
struct Object {Context& c;unsigned u;~Object() noexcept;};
using Reg=CleanupRegistry<Object,2,2,std::uint8_t>;
struct Context {
    Reg* registry=nullptr;
    unsigned remaining=0, calls=0, order=0;
};
Object::~Object() noexcept {
    if(!c.registry)return;
    need(c.remaining&(1u<<u));if(u==0)need(c.remaining&2);
    need(c.registry->tick(2)==Reg::Tick::busy);
    Reg::Owners empty{};Reg::Graph graph{};need(!c.registry->admit(graph,empty));
    c.remaining^=1u<<u;++c.calls;c.order=c.order*10+u+1;
}
static Reg::Owners make(Context& c,unsigned n){Reg::Owners a{};c.remaining=n==2?3:2;
    if(n==2)a[0].reset(new Object{c,0});
    a[1].reset(new Object{c,1});return a;}
static char code(Reg::Tick t){switch(t){case Reg::Tick::idle:return 'I';case Reg::Tick::busy:return 'B';case Reg::Tick::paused:return 'P';case Reg::Tick::completed:return 'D';case Reg::Tick::cancelled:return 'C';}std::abort();}
int main(){
    unsigned cases=0,calls=0,cancellations=0,ticks=0;
    for(unsigned na=1;na<=2;++na)for(unsigned nb=1;nb<=2;++nb)
    for(unsigned budget=1;budget<=2;++budget)for(unsigned cancel=0;cancel<=4;++cancel)
    for(unsigned target=0;target<2;++target)for(unsigned discard=0;discard<2;++discard){
        Reg reg;Context a{&reg},b{&reg};auto aa=make(a,na),bb=make(b,nb);
        Reg::Graph g;g.needs[0]=2;
        auto ha=reg.admit(g,aa),hb=reg.admit(g,bb);need(ha&&hb&&ha->slot()==0&&hb->slot()==1);
        need(!aa[0]&&!aa[1]&&!bb[0]&&!bb[1]);
        Context extra;auto cc=make(extra,2);need(!reg.admit(g,cc)&&cc[0]&&cc[1]);
        bool accepted=false;auto handle=target?hb:ha;
        if(discard){ha.reset();hb.reset();}
        std::printf("%u\t%u\t%u\t%u\t%u\t%u\t",na,nb,budget,cancel,target,discard);
        for(unsigned step=0;step<5;++step){
            if(step==cancel){accepted=reg.request_cancel(*handle);if(accepted){++cancellations;need(!reg.request_cancel(*handle));}}
            auto t=reg.tick(budget);std::putchar(code(t));++ticks;
        }
        need(a.remaining==0&&b.remaining==0&&a.calls==na&&b.calls==nb);
        need(!reg.contains(*handle)&&!reg.request_cancel(*handle));
        need(reg.tick(1)==Reg::Tick::idle);
        std::printf("\t%d\t%u\t%u\n",accepted,a.order,b.order);++cases;calls+=a.calls+b.calls;
    }
    // Foreign and stale handles; rejected graph leaves owners unchanged.
    {Reg reg,foreign;Context a{&reg},b{&reg},c{&foreign};Reg::Graph g;g.needs[0]=2;
     auto aa=make(a,2),bb=make(b,2),cc=make(c,2);
     auto old=reg.admit(g,aa);need(old&&reg.tick(2)==Reg::Tick::completed);
     auto fresh=reg.admit(g,bb);auto other=foreign.admit(g,cc);need(fresh&&other&&fresh->slot()==old->slot()&&fresh->generation()!=old->generation());
     need(!reg.request_cancel(*old)&&!reg.request_cancel(*other)&&!foreign.request_cancel(*fresh));
     need(reg.tick(2)==Reg::Tick::completed&&foreign.tick(2)==Reg::Tick::completed);
     Reg::Graph bad;bad.needs[1]=2;Context d;auto dd=make(d,1);need(!reg.admit(bad,dd)&&dd[1]);}
    // Small generation type exhausts both slots without wrap or reuse.
    {Reg reg;Reg::Graph g;g.needs[0]=2;std::optional<Reg::Handle> first;
     for(unsigned i=0;i<508;++i){Context c{&reg};auto a=make(c,1);auto h=reg.admit(g,a);need(h&&h->generation()==i%254+1&&h->slot()==i/254);
        if(i==0)first=h;else need(!reg.request_cancel(*first));need(reg.tick(1)==Reg::Tick::completed&&c.remaining==0);}
     Context c;auto a=make(c,1);need(!reg.admit(g,a)&&a[1]);}
    // Scheduler progress is independent of handles; zero budget rotates fairly.
    {Reg reg;Context a{&reg},b{&reg};Reg::Graph g;g.needs[0]=2;
     auto aa=make(a,2),bb=make(b,1);need(reg.admit(g,aa).has_value()&&reg.admit(g,bb).has_value());
     need(reg.tick(0)==Reg::Tick::paused&&a.calls==0&&b.calls==0);
     need(reg.tick(1)==Reg::Tick::completed&&b.calls==1&&a.calls==0);
     need(reg.tick(1)==Reg::Tick::paused&&reg.tick(1)==Reg::Tick::completed&&a.order==12);}
    // Scope exit drains paused continuations; discard all handles.
    {Context a,b;{Reg reg;a.registry=b.registry=&reg;Reg::Graph g;g.needs[0]=2;
        auto aa=make(a,2),bb=make(b,2);need(reg.admit(g,aa).has_value()&&reg.admit(g,bb).has_value());need(reg.tick(1)==Reg::Tick::paused);}
     need(a.remaining==0&&b.remaining==0&&a.order==12&&b.order==12);}
    std::fprintf(stderr,"CBC_REGISTRY_PASS cases=%u calls=%u cancellations=%u ticks=%u generations=508 controls=4\n",cases,calls,cancellations,ticks);
}
