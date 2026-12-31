// Native bounded concurrent regression for TreeLedger; not a general proof.
#include "CbcTreeLedgerV1.hpp"
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <thread>
using L=atto_cbc_v1::TreeLedger<2,3,3>;
constexpr L::Parents parents{0,0,0};
constexpr L::Snapshot cap{{{1,1},{1,1},{1,1}}};
static void require(bool b){if(!b)std::abort();}
template<class A,class B,class C> void race(A a,B b,C c){
    std::barrier start(4);
    std::thread t([&]{start.arrive_and_wait();a();});
    std::thread u([&]{start.arrive_and_wait();b();});
    std::thread v([&]{start.arrive_and_wait();c();});
    start.arrive_and_wait();t.join();u.join();v.join();
}
int main(){
    constexpr unsigned iterations=128;
    for(unsigned i=0;i<iterations;++i){
        {
            L l(parents,cap);std::array<std::optional<L::Handle>,3> h{};
            race([&]{h[0]=l.reserve(0,{1,1});},[&]{h[1]=l.reserve(1,{1,1});},[&]{h[2]=l.reserve(2,{1,1});});
            require(unsigned(bool(h[0]))+unsigned(bool(h[1]))+unsigned(bool(h[2]))==1);
            L::Snapshot expected{};expected[0]={1,1};
            for(unsigned j=0;j<3;++j)if(h[j])expected[j]={1,1};
            require(l.used()==expected&&l.status(0)->active==1);
            for(auto& r:h)if(r)require(l.retire(*r));
            require(l.used()==L::Snapshot{});
        }
        {
            L l(parents,cap);auto h=l.reserve(1,{1,1});require(bool(h));
            std::optional<L::Handle> moved;bool retired=false,closed=false;
            race([&]{moved=l.transfer(*h,2);},[&]{retired=l.retire(*h);},[&]{closed=l.close_subtree(0);});
            require(closed&&bool(moved)!=retired&&l.status(0)->closed);
            require(!l.retire(*h)&&!l.reserve(2,{0,0}));
            require(l.status(0)->active==unsigned(bool(moved)));
            if(moved){require(l.used()==L::Snapshot{{{1,1},{0,0},{1,1}}});require(l.retire(*moved));}
            require(l.used()==L::Snapshot{}&&l.wait_until_drained(0,L::Clock::now())==L::Drain::drained);
        }
        {
            L l(parents,cap);auto a=l.reserve(1,{0,0}),b=l.reserve(2,{0,0});require(a&&b);
            require(l.close_subtree(0));require(l.status(0)->active==2&&l.used()==L::Snapshot{});
            require(l.wait_until_drained(0,L::Clock::now())==L::Drain::pending);
            bool ra=false,rb=false;L::Drain observed=L::Drain::open;
            race([&]{ra=l.retire(*a);},[&]{rb=l.retire(*b);},[&]{observed=l.wait_until_drained(0,L::Clock::now()+std::chrono::seconds(2));});
            require(ra&&rb&&(observed==L::Drain::drained||observed==L::Drain::pending));
            require(l.status(0)->active==0&&l.wait_until_drained(0,L::Clock::now())==L::Drain::drained);
            require(!l.retire(*a)&&!l.retire(*b)&&l.used()==L::Snapshot{});
        }
    }
    std::printf("CBC_THREE_WAY_PASS races=%u per_family=%u\n",3*iterations,iterations);
}
