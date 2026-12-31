#include "CbcCooperativeDropV1.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <type_traits>
using namespace atto_cbc_v1;
using Exec=CooperativeDrop<3>;
static void need(bool b){if(!b)std::abort();}
struct Context;
struct Obj {Context& c;unsigned u;~Obj() noexcept;};
struct Context {
    DropGraph<3> g;
    Exec* exec=nullptr;
    std::array<Obj*,3> ptr{};
    std::array<unsigned,3> order{};
    unsigned count=0, trigger=4, inside=0, requests=0;
};
Obj::~Obj() noexcept {
    need(c.ptr[u]==this && (c.exec->remaining()&(1u<<u)));
    for(unsigned v=0;v<3;++v)if(c.g.needs[u]&(1u<<v))need(c.ptr[v]);
    need(c.exec->advance(3)==Exec::Result::busy);
    if(c.inside&&c.count==c.trigger){need(c.exec->request_cancel());++c.requests;need(!c.exec->request_cancel());}
    need(c.count<3);c.order[c.count++]=u;
}
struct Arg{Context* c;unsigned u;};
static void drop(void* raw) noexcept {auto a=*static_cast<Arg*>(raw);auto& p=a.c->ptr[a.u];need(p);p->~Obj();std::free(p);p=nullptr;}
static void never(void*) noexcept {std::abort();}
static std::optional<DropGraph<3>::Plan> oracle(const DropGraph<3>& g,unsigned live){
    for(unsigned u=0;u<3;++u)if((live&(1u<<u))&&(g.needs[u]&~live))return std::nullopt;
    std::array<unsigned,3> p{2,1,0};
    do {DropGraph<3>::Plan out;unsigned left=live;bool ok=true;
        for(auto u:p)if(live&(1u<<u)){
            for(unsigned v=0;v<3;++v)if((left&(1u<<v))&&(g.needs[v]&(1u<<u)))ok=false;
            out.order[out.count++]=u;left&=~(1u<<u);
        }
        if(ok)return out;
    }while(std::prev_permutation(p.begin(),p.end()));return std::nullopt;
}
int main(){
    static_assert(!std::is_copy_constructible_v<Exec> && !std::is_move_constructible_v<Exec>);
    unsigned cases=0,admitted=0,callbacks=0,cancelled=0,paused=0;
    for(unsigned mask=0;mask<512;++mask)for(unsigned live=0;live<8;++live)
    for(unsigned trigger=0;trigger<5;++trigger)for(unsigned budget=1;budget<=3;++budget)for(unsigned inside=0;inside<2;++inside){
        Context c;c.trigger=trigger;c.inside=inside;
        for(unsigned u=0;u<3;++u)c.g.needs[u]=(mask>>(3*u))&7u;
        auto expected=oracle(c.g,live);
        std::array<Arg,3> args{};std::array<Exec::Action,3> actions{};
        for(unsigned u=0;u<3;++u){args[u]={&c,u};actions[u]={expected?drop:never,&args[u]};
            if(expected&&(live&(1u<<u))){auto p=std::malloc(sizeof(Obj));need(p);c.ptr[u]=::new(p) Obj{c,u};}}
        Exec exec(c.g,live,actions);c.exec=&exec;
        ++cases;std::printf("%u\t%u\t%u\t%u\t%u\t",mask,live,trigger,budget,inside);
        if(!expected){need(!exec.request_cancel()&&exec.advance(0)==Exec::Result::rejected&&exec.advance(3)==Exec::Result::rejected&&exec.remaining()==live);std::puts("REJECT");continue;}
        ++admitted;
        // Zero budget may complete an empty graph but never dispatch a callback.
        auto state=Exec::Result::paused;
        if(expected->count){need(exec.advance(0)==Exec::Result::paused&&c.count==0&&exec.remaining()==live);++paused;}
        unsigned steps=0;
        do {
            if(!inside&&c.count>=trigger&&!exec.cancellation_requested()){need(exec.request_cancel());++c.requests;need(!exec.request_cancel());}
            const unsigned before=c.count;state=exec.advance(budget);++steps;
            need(c.count-before<=budget);
            unsigned left=live;for(unsigned i=0;i<c.count;++i)left&=~(1u<<c.order[i]);
            need(exec.remaining()==left);
            if(state==Exec::Result::paused){need(left!=0&&c.count-before==budget);++paused;}
        }while(state==Exec::Result::paused);
        need(state==(c.requests?Exec::Result::cancelled:Exec::Result::completed));
        need(c.count==expected->count&&c.order==expected->order&&exec.remaining()==0);
        need(exec.cancellation_requested()==(c.requests!=0)&&!exec.request_cancel()&&exec.advance(3)==Exec::Result::already_completed);
        for(auto p:c.ptr)need(!p);
        callbacks+=c.count;cancelled+=c.requests;
        std::printf("%u\t%u\t",c.requests,steps);for(unsigned i=0;i<c.count;++i)std::putchar('0'+c.order[i]);std::putchar('\n');
    }
    DropGraph<3> g;std::array<Exec::Action,3> a{};a[2]={never,nullptr};
    Exec missing(g,5,a);need(!missing.request_cancel()&&missing.advance(3)==Exec::Result::rejected&&missing.remaining()==5);
    Exec empty(g,0,a);need(empty.request_cancel()&&empty.advance(0)==Exec::Result::cancelled&&!empty.request_cancel());
    Exec invalid(g,8,a);need(invalid.advance(3)==Exec::Result::rejected);
    std::fprintf(stderr,"CBC_COOP_DROP_PASS cases=%u admitted=%u callbacks=%u cancelled=%u paused=%u controls=3\n",cases,admitted,callbacks,cancelled,paused);
}
