#include "CbcDropExecutorV1.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <type_traits>
using namespace atto_cbc_v1;
using Exec=DropExecutor<4>;
static void need(bool v){if(!v)std::abort();}
struct Context;
struct Object { Context& c; unsigned u; ~Object() noexcept; };
struct Context {
    DropGraph<4> graph;
    Exec* exec=nullptr;
    std::array<Object*,4> ptr{};
    std::array<unsigned,4> order{};
    unsigned count=0, reentry=0;
};
Object::~Object() noexcept {
    need(c.ptr[u]==this);
    need(c.exec->remaining()&(1u<<u));
    for(unsigned v=0;v<4;++v)if(c.graph.needs[u]&(1u<<v))need(c.ptr[v]);
    need(c.exec->run()==Exec::Result::busy);++c.reentry;
    need(c.count<4);c.order[c.count++]=u;
}
struct Arg { Context* c; unsigned u; };
static void destroy(void* v) noexcept {
    auto a=*static_cast<Arg*>(v);auto& p=a.c->ptr[a.u];need(p);
    p->~Object();std::free(p);p=nullptr;
}
static void never(void*) noexcept {std::abort();}
static std::optional<DropGraph<4>::Plan> oracle(const DropGraph<4>& g,unsigned live){
    for(unsigned u=0;u<4;++u)if((live&(1u<<u))&&(g.needs[u]&~live))return std::nullopt;
    std::array<unsigned,4> p{3,2,1,0};
    do{
        DropGraph<4>::Plan out;for(auto u:p)if(live&(1u<<u))out.order[out.count++]=u;
        unsigned remaining=live;bool ok=true;
        for(unsigned i=0;i<out.count;++i){auto u=out.order[i];
            for(unsigned v=0;v<4;++v)if((remaining&(1u<<v))&&(g.needs[v]&(1u<<u)))ok=false;
            remaining&=~(1u<<u);
        }if(ok)return out;
    }while(std::prev_permutation(p.begin(),p.end()));return std::nullopt;
}
int main(){
    static_assert(!std::is_copy_constructible_v<Exec> && !std::is_move_constructible_v<Exec>);
    unsigned cases=0,accepted=0,callbacks=0,reentries=0;
    for(unsigned mask=0;mask<65536;++mask)for(unsigned live=0;live<16;++live){
        Context c;for(unsigned u=0;u<4;++u)c.graph.needs[u]=(mask>>(4*u))&15u;
        auto expected=oracle(c.graph,live);
        std::array<Arg,4> args{};std::array<Exec::Action,4> actions{};
        for(unsigned u=0;u<4;++u){args[u]={&c,u};actions[u]={expected?destroy:never,&args[u]};
            if(expected&&(live&(1u<<u))){auto p=std::malloc(sizeof(Object));need(p);c.ptr[u]=::new(p) Object{c,u};}}
        auto graph=c.graph;Exec exec(graph,live,actions);c.exec=&exec;
        // Mutating caller-owned inputs after construction cannot change the plan/actions.
        graph.needs.fill(15);actions.fill({never,nullptr});
        auto result=exec.run();++cases;
        std::printf("%u\t%u\t",mask,live);
        if(expected){++accepted;need(result==Exec::Result::completed&&exec.remaining()==0);
            need(c.count==expected->count&&c.order==expected->order&&c.reentry==c.count);
            need(exec.run()==Exec::Result::already_completed);callbacks+=c.count;reentries+=c.reentry;
            for(unsigned i=0;i<c.count;++i)std::putchar('0'+c.order[i]);
        }else{need(result==Exec::Result::rejected&&exec.remaining()==live&&c.count==0);need(exec.run()==Exec::Result::rejected);std::printf("REJECT");}
        std::putchar('\n');for(auto p:c.ptr)need(!p);
    }
    // Missing action rejects before any callbacks; invalid domain likewise.
    DropGraph<4> g;std::array<Exec::Action,4> a{};a[3]={never,nullptr};
    Exec missing(g,9,a);need(missing.run()==Exec::Result::rejected&&missing.remaining()==9);
    Exec invalid(g,16,a);need(invalid.run()==Exec::Result::rejected&&invalid.remaining()==16);
    Exec empty(g,0,a);need(empty.run()==Exec::Result::completed&&empty.run()==Exec::Result::already_completed);
    need(cases==1048576&&accepted==88671&&callbacks==32572&&reentries==callbacks);
    std::fprintf(stderr,"CBC_DROP_EXEC_PASS cases=%u accepted=%u callbacks=%u reentries=%u controls=3\n",cases,accepted,callbacks,reentries);
}
