#include "CbcTreeLedgerV1.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
using L=atto_cbc_v1::TreeLedger<2,7,4>;
static void need(bool ok){if(!ok)std::abort();}
int main(){
    const L::Parents p{0,0,0,1,1,2,5};
    const L::Snapshot caps{{{10,10},{8,8},{8,8},{6,6},{6,6},{7,7},{6,6}}};
    unsigned cases=0,races=0;
    for(unsigned rep=0;rep<32;++rep){
        L l(p,caps),foreign(p,caps);
        auto a=l.reserve(3,{6,4}),b=l.reserve(6,{4,6}),f=foreign.reserve(3,{6,4});need(a&&b&&f);
        L::Snapshot full{{{10,10},{6,4},{4,6},{6,4},{0,0},{4,6},{4,6}}};need(l.used()==full);
        need(!l.transfer(*a,6)&&!l.transfer(*a,7)&&!l.reserve(0,{1,0})&&l.used()==full);
        need(!l.retire(*f)&&!foreign.retire(*a));need(foreign.retire(*f));
        auto sibling=l.transfer(*a,4);need(sibling.has_value());
        need(l.used()[0]==full[0]&&l.used()[1]==full[1]&&l.used()[3]==L::Counts{}&&l.used()[4]==L::Counts{6,4});
        need(!l.retire(*a));need(l.retire(*b));
        auto down=l.transfer(*sibling,6);need(down.has_value());
        L::Snapshot deep{{{6,4},{0,0},{6,4},{0,0},{0,0},{6,4},{6,4}}};need(l.used()==deep);
        auto up=l.transfer(*down,2);need(up.has_value());need(l.used()[0]==deep[0]&&l.used()[2]==deep[2]&&l.used()[5]==L::Counts{}&&l.used()[6]==L::Counts{});
        auto root=l.transfer(*up,0);need(root.has_value());need(l.used()[0]==L::Counts{6,4}&&l.used()[2]==L::Counts{});
        need(!l.retire(*sibling)&&!l.retire(*down)&&!l.retire(*up));
        std::latch start(1);std::atomic<unsigned> wins{0};auto done=[&]{start.wait();if(l.retire(*root))++wins;};
        std::thread x(done),y(done);start.count_down();x.join();y.join();need(wins==1&&l.used()==L::Snapshot{});++races;
        auto newer=l.reserve(3,{6,4});need(newer.has_value()&&!l.retire(*root)&&l.retire(*newer));need(l.used()==L::Snapshot{});++cases;
    }
    // Intermediate limit must reject even when leaf and root fit.
    {auto c=caps;c[5]={3,3};L l(p,c);auto a=l.reserve(3,{4,4});need(a.has_value());auto before=l.used();need(!l.reserve(6,{4,4})&&!l.transfer(*a,6)&&l.used()==before);need(l.retire(*a));}
    bool invalid=false;try{L bad({0,0,2,1,1,2,5},caps);}catch(const std::invalid_argument&){invalid=true;}need(invalid);
    std::printf("CBC_TREE_LEDGER_PASS cases=%u races=%u invalid_topology=1\n",cases,races);
}
