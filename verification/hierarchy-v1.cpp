#include "CbcHierarchicalLedgerV1.hpp"
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <latch>
#include <thread>
using L=atto_cbc_v1::HierarchicalLedger<2,2,4>;
static void need(bool ok){if(!ok)std::abort();}
int main(){
    unsigned cases=0,races=0;
    for(unsigned rep=0;rep<64;++rep){
        L l({10,10},{{{8,7},{8,7}}});L other({10,10},{{{8,7},{8,7}}});
        auto a=l.reserve(0,{6,4}), b=l.reserve(1,{4,6}), foreign=other.reserve(0,{6,4});
        need(a&&b&&foreign);auto full=l.used();need(full.root==L::Counts{10,10});
        need(!l.reserve(0,{1,0})&&!l.reserve(1,{0,1}));need(l.used()==full);
        need(!l.transfer(*a,1)&&!l.transfer(*a,0)&&!l.transfer(*a,2));need(l.used()==full);
        need(!l.retire(*foreign)&&!other.retire(*a));need(other.retire(*foreign));
        need(l.retire(*b));auto before=l.used();need(!l.reserve(0,{3,0})&&!l.reserve(0,{0,4}));need(l.used()==before);
        auto moved=l.transfer(*a,1);need(moved.has_value());auto after=l.used();
        need(after.root==before.root&&after.child[0]==L::Counts{}&&after.child[1]==L::Counts{6,4});
        need(!l.retire(*a)&&!l.transfer(*a,0));need(l.used()==after);
        std::atomic<unsigned> won{0};std::latch start(1);
        auto finish=[&]{start.wait();if(l.retire(*moved))++won;};
        std::thread t(finish),u(finish);start.count_down();t.join();u.join();need(won==1);++races;
        need(l.used()==L::Snapshot{});auto next=l.reserve(0,{6,4});need(next.has_value());need(!l.retire(*moved));need(l.retire(*next));
        need(l.used()==L::Snapshot{});++cases;
    }
    std::printf("CBC_HIERARCHY_PASS cases=%u duplicate_races=%u\n",cases,races);
}
