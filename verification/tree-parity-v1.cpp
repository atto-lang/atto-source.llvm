#include "CbcTreeLedgerV1.hpp"
#include <cstdio>
#include <cstdlib>
using L=atto_cbc_v1::TreeLedger<2,6,2>;
static constexpr L::Parents parent{0,0,0,1,2,4};
static constexpr L::Snapshot cap{{{3,3},{2,2},{3,3},{2,2},{2,3},{3,3}}};
static constexpr std::array<L::Counts,2> charges{{{2,1},{1,2}}};
static constexpr std::array<std::size_t,3> nodes{0,3,5};
static void require(bool b){if(!b)std::abort();}
int main(){
    unsigned accepted=0,denied=0;
    constexpr unsigned radix=18, histories=radix*radix*radix*radix;
    for(unsigned h=0;h<histories;++h){
        L l(parent,cap);std::array<std::optional<L::Handle>,2> live{},old{};
        unsigned code=h;std::printf("%u",h);
        for(unsigned step=0;step<4;++step){
            unsigned a=code%radix;code/=radix;unsigned owner=a%2,op=a/2;
            auto before=l.used();bool ok=false;
            if(op<3&&!live[owner]){auto r=l.reserve(nodes[op],charges[owner]);if(r){live[owner]=r;ok=true;}}
            else if(op>=3&&op<6&&live[owner]){auto r=l.transfer(*live[owner],nodes[op-3]);if(r){old[owner]=live[owner];live[owner]=r;ok=true;}}
            else if(op==6&&live[owner]){ok=l.retire(*live[owner]);require(ok);old[owner]=live[owner];live[owner].reset();}
            else if(op==7&&old[owner]){ok=l.retire(*old[owner]);require(!ok);}
            else if(op==8&&old[owner]){ok=l.transfer(*old[owner],5).has_value();require(!ok);}
            auto after=l.used();if(!ok)require(before==after);
            ok?++accepted:++denied;std::printf("\t%u",unsigned(ok));
            for(auto v:after)std::printf(",%llu,%llu",(unsigned long long)v[0],(unsigned long long)v[1]);
        }
        std::putchar('\n');for(auto& r:live)if(r)require(l.retire(*r));require(l.used()==L::Snapshot{});
    }
    std::fprintf(stderr,"CBC_TREE_PARITY_PASS histories=%u operations=%u accepted=%u denied=%u\n",histories,histories*4,accepted,denied);
}
