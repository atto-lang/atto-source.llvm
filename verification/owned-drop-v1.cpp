#include "CbcOwnedDropV1.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
using namespace atto_cbc_v1;
static void need(bool b){if(!b)std::abort();}
struct Context;
struct Obj {Context& c;unsigned u;~Obj() noexcept;};
using Owner=OwnedDrop<Obj,3>;
struct Context {
    DropGraph<3> graph;
    Owner* owner=nullptr;
    unsigned live=0,count=0,inside=0,accepted_cancel=0;
    std::array<unsigned,3> order{};
};
Obj::~Obj() noexcept {
    if(!c.owner)return;
    need(c.live&(1u<<u));need((c.graph.needs[u]&~c.live)==0);
    need(c.owner->remaining()==c.live);
    need(c.owner->advance(3)==Owner::Result::busy);
    if(c.inside){if(c.owner->request_cancel())++c.accepted_cancel;need(!c.owner->request_cancel());}
    c.order[c.count++]=u;c.live&=~(1u<<u);
}
static std::optional<DropGraph<3>::Plan> oracle(const DropGraph<3>& g,unsigned live){
    for(unsigned u=0;u<3;++u)if((live&(1u<<u))&&(g.needs[u]&~live))return std::nullopt;
    std::array<unsigned,3> p{2,1,0};
    do{DropGraph<3>::Plan out;unsigned left=live;bool ok=true;
        for(auto u:p)if(live&(1u<<u)){
            for(unsigned v=0;v<3;++v)if((left&(1u<<v))&&(g.needs[v]&(1u<<u)))ok=false;
            out.order[out.count++]=u;left&=~(1u<<u);
        }
        if(ok)return out;
    }while(std::prev_permutation(p.begin(),p.end()));return std::nullopt;
}
int main(){
    static_assert(!std::is_move_constructible_v<Owner> && !std::is_copy_constructible_v<Owner>);
    unsigned cases=0,admitted=0,callbacks=0,fallback=0,explicit_calls=0;
    for(unsigned mask=0;mask<512;++mask)for(unsigned live=0;live<8;++live)
    for(unsigned budget=0;budget<4;++budget)for(unsigned inside=0;inside<2;++inside){
        Context c;c.live=live;c.inside=inside;
        for(unsigned u=0;u<3;++u)c.graph.needs[u]=(mask>>(3*u))&7u;
        auto expected=oracle(c.graph,live);Owner::Owners incoming{};
        for(unsigned u=0;u<3;++u)if(live&(1u<<u))incoming[u].reset(new Obj{c,u});
        ++cases;std::printf("%u\t%u\t%u\t%u\t",mask,live,budget,inside);
        unsigned prefix=0;
        {
            Owner owner(c.graph,incoming);need(owner.valid()==expected.has_value());
            if(!expected){
                need(owner.advance(3)==Owner::Result::rejected&&!owner.request_cancel());
                for(unsigned u=0;u<3;++u)need(bool(incoming[u])==bool(live&(1u<<u)));
            }else{
                ++admitted;c.owner=&owner;for(auto& p:incoming)need(!p);
                auto result=owner.advance(budget);prefix=c.count;
                need(prefix==std::min<std::size_t>(budget,expected->count));
                need(owner.remaining()==c.live);
                if(prefix<expected->count)need(result==Owner::Result::paused);
                else need(result==(c.accepted_cancel?Owner::Result::cancelled:Owner::Result::completed));
            }
        }
        c.owner=nullptr;
        if(!expected){need(c.count==0&&c.live==live);for(unsigned u=0;u<3;++u)need(bool(incoming[u])==bool(live&(1u<<u)));std::puts("REJECT");continue;}
        need(c.count==expected->count&&c.order==expected->order&&c.live==0);
        callbacks+=c.count;explicit_calls+=prefix;fallback+=c.count-prefix;
        std::printf("%u\t%u\t",prefix,c.count-prefix);for(unsigned i=0;i<c.count;++i)std::putchar('0'+c.order[i]);std::putchar('\n');
    }
    // Caller exception abandons a partially advanced owning scope.
    Context c;c.live=7;c.graph.needs[0]=4;
    Owner::Owners incoming{};for(unsigned u=0;u<3;++u)incoming[u].reset(new Obj{c,u});
    bool caught=false;
    try{Owner owner(c.graph,incoming);need(owner.valid());c.owner=&owner;
        need(owner.advance(1)==Owner::Result::paused);throw 7;
    }catch(int x){need(x==7);caught=true;}
    c.owner=nullptr;need(caught&&c.live==0&&c.count==3&&c.order==std::array<unsigned,3>{1,0,2});
    need(callbacks==explicit_calls+fallback);
    std::fprintf(stderr,"CBC_OWNED_DROP_PASS cases=%u admitted=%u callbacks=%u explicit=%u fallback=%u controls=1\n",cases,admitted,callbacks,explicit_calls,fallback);
}
