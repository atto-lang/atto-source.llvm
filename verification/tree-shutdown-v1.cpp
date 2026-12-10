#include "CbcTreeLedgerV1.hpp"
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
using L=atto_cbc_v1::TreeLedger<2,6,4>;
using D=L::Drain;
static constexpr L::Parents parent{0,0,0,1,2,4};
static constexpr L::Snapshot cap{{{8,8},{5,5},{5,5},{5,5},{5,5},{5,5}}};
static void need(bool b){if(!b)std::abort();}
int main(){
    unsigned cases=0,races=0;
    for(unsigned rep=0;rep<32;++rep){
        L l(parent,cap);
        auto a=l.reserve(3,{4,3}),z=l.reserve(1,{0,0}),b=l.reserve(5,{1,2});need(a&&z&&b);
        need(l.wait_until_drained(1,L::Clock::now())==D::open);
        need(!l.status(6)&&l.wait_until_drained(6,L::Clock::now())==D::invalid_node);
        need(l.close_subtree(1)&&!l.close_subtree(3)&&!l.close_subtree(6));
        auto s=l.status(1);need(s&&s->closed&&s->active==2);
        auto before=l.used();need(!l.reserve(3,{0,0})&&!l.reserve(1,{1,0}));
        need(!l.transfer(*a,1)&&!l.transfer(*b,3)&&l.used()==before);
        auto moved=l.transfer(*a,5);need(moved.has_value());
        need(l.used()[0]==before[0]&&l.used()[1]==L::Counts{});
        need(l.status(1)->active==1&&l.wait_until_drained(1,L::Clock::now())==D::pending);
        std::latch ready(1);D result=D::open;
        std::thread w([&]{ready.count_down();result=l.wait_until_drained(1,L::Clock::now()+std::chrono::seconds(2));});
        ready.wait();need(l.retire(*z));w.join();need(result==D::drained);
        need(!l.retire(*a)&&l.status(2)->active==2&&!l.status(2)->closed);
        need(l.close_subtree(0)&&l.status(5)->closed);
        need(!l.reserve(0,{0,0})&&!l.transfer(*moved,2));
        need(l.wait_until_drained(0,L::Clock::now())==D::pending);
        need(l.retire(*moved)&&l.retire(*b));need(l.wait_until_drained(0,L::Clock::now())==D::drained&&l.used()==L::Snapshot{});
        ++cases;
        // Close races with admission and a transfer into the same subtree.
        L r(parent,cap);auto x=r.reserve(5,{1,2});need(x.has_value());
        std::optional<L::Handle> admitted,transferred;
        std::latch go(1);std::thread t([&]{go.wait();need(r.close_subtree(1));});
        std::thread u([&]{go.wait();admitted=r.reserve(3,{2,1});});
        std::thread v([&]{go.wait();transferred=r.transfer(*x,3);});
        go.count_down();t.join();u.join();v.join();
        auto state=r.status(1);need(state&&state->closed&&state->active==std::size_t(bool(admitted))+std::size_t(bool(transferred)));
        need(!r.reserve(3,{0,0}));
        if(admitted)need(r.retire(*admitted));
        if(transferred){need(!r.retire(*x));need(r.retire(*transferred));}else need(r.retire(*x));
        need(r.wait_until_drained(1,L::Clock::now())==D::drained&&r.used()==L::Snapshot{});++races;
    }
    std::printf("CBC_TREE_SHUTDOWN_PASS cases=%u races=%u\n",cases,races);
}
