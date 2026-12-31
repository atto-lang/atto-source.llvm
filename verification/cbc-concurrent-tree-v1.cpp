// Actual native host-ledger races; not a general linearizability proof.
#include "CbcTreeLedgerV1.hpp"
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <thread>
using L=atto_cbc_v1::TreeLedger<2,3,2>;
constexpr L::Parents parents{0,0,0};
constexpr L::Snapshot cap{{{1,1},{1,1},{1,1}}};
static void require(bool b){if(!b)std::abort();}
template<class A,class B> void race(A a,B b){
    std::barrier start(3);
    std::thread t([&]{start.arrive_and_wait();a();});
    std::thread u([&]{start.arrive_and_wait();b();});
    start.arrive_and_wait();t.join();u.join();
}
int main(){
    constexpr unsigned iterations=256;
    for(unsigned i=0;i<iterations;++i){
        {
            L l(parents,cap);std::optional<L::Handle> a,b;
            race([&]{a=l.reserve(1,{1,1});},[&]{b=l.reserve(2,{1,1});});
            require(a.has_value()!=b.has_value());
            L::Snapshot expected{};expected[0]={1,1};expected[a?1:2]={1,1};
            require(l.used()==expected);require(l.status(0)->active==1);
            require(l.retire(a?*a:*b));require(l.used()==L::Snapshot{});
        }
        {
            L l(parents,cap);auto h=l.reserve(1,{1,1});require(h.has_value());
            std::optional<L::Handle> moved;bool retired=false;
            race([&]{moved=l.transfer(*h,2);},[&]{retired=l.retire(*h);});
            require(moved.has_value()!=retired);require(!l.retire(*h));
            require(!l.transfer(*h,1));
            if(moved){require(l.used()==L::Snapshot{{{1,1},{0,0},{1,1}}});require(l.retire(*moved));}
            require(l.used()==L::Snapshot{});
        }
        {
            L l(parents,cap);std::optional<L::Handle> h;bool closed=false;
            race([&]{h=l.reserve(1,{1,1});},[&]{closed=l.close_subtree(0);});
            require(closed&&l.status(1)->closed);require(!l.reserve(2,{0,0}));
            require(l.status(0)->active==unsigned(h.has_value()));
            require(l.wait_until_drained(0,L::Clock::now())==(h?L::Drain::pending:L::Drain::drained));
            if(h)require(l.retire(*h));
            require(l.wait_until_drained(0,L::Clock::now())==L::Drain::drained);
            require(l.used()==L::Snapshot{});
        }
    }
    std::printf("CBC_CONCURRENT_TREE_PASS races=%u competing_reservations=%u transfer_retire=%u close_reserve=%u\n",3*iterations,iterations,iterations,iterations);
}
