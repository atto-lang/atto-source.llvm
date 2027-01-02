#include "CbcDropOrderV1.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string_view>
using atto_cbc_v1::DropGraph;
static void need(bool v){if(!v)std::abort();}
// Independent permutation oracle: every live dependent precedes its prerequisites.
static std::optional<DropGraph<4>::Plan> oracle(const DropGraph<4>& g,unsigned live){
    for(unsigned u=0;u<4;++u)if((live&(1u<<u))&&(g.needs[u]&~live))return std::nullopt;
    std::array<unsigned,4> p{3,2,1,0};
    do{
        DropGraph<4>::Plan out;
        for(auto u:p)if(live&(1u<<u))out.order[out.count++]=u;
        unsigned remaining=live;bool ok=true;
        for(unsigned i=0;i<out.count;++i){
            auto u=out.order[i];
            for(unsigned v=0;v<4;++v)if((remaining&(1u<<v))&&(g.needs[v]&(1u<<u)))ok=false;
            remaining&=~(1u<<u);
        }
        if(ok)return out;
    }while(std::prev_permutation(p.begin(),p.end()));
    return std::nullopt;
}
int main(int argc,char**argv){
    bool trace=argc==2&&std::string_view(argv[1])=="--trace";need(argc==1||trace);
    unsigned cases=0,accepted=0,drops=0;
    for(unsigned mask=0;mask<65536;++mask){
        DropGraph<4> g;for(unsigned u=0;u<4;++u)g.needs[u]=(mask>>(4*u))&15u;
        for(unsigned live=0;live<16;++live){
            auto p=g.plan(live),q=oracle(g,live);need(p.has_value()==q.has_value());++cases;
            if(trace)std::printf("%u\t%u\t",mask,live);
            if(p){++accepted;need(p->count==q->count&&p->order==q->order);drops+=p->count;
                // Real allocations: assert prerequisites remain allocated until dependent release.
                std::array<void*,4> ptr{};for(unsigned u=0;u<4;++u)if(live&(1u<<u)){ptr[u]=std::malloc(8);need(ptr[u]);}
                for(unsigned i=0;i<p->count;++i){auto u=p->order[i];need(ptr[u]);
                    for(unsigned v=0;v<4;++v)if(g.needs[u]&(1u<<v))need(ptr[v]);
                    std::free(ptr[u]);ptr[u]=nullptr;if(trace)std::putchar('0'+u);
                }
                need(std::all_of(ptr.begin(),ptr.end(),[](auto x){return x==nullptr;}));
            }else if(trace)std::printf("REJECT");
            if(trace)std::putchar('\n');
        }
    }
    DropGraph<4> g;need(!g.plan(16));g.needs[0]=16;need(!g.plan(0));
    DropGraph<64> wide;wide.needs[63]=1;auto p=wide.plan((1ull<<63)|1);need(p&&p->count==2&&p->order[0]==63&&p->order[1]==0);
    if(!trace)std::printf("CBC_DROP_ORDER_PASS cases=%u accepted=%u rejected=%u drops=%u controls=3\n",cases,accepted,cases-accepted,drops);
}
