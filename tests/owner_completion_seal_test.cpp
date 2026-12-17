#include "OwnerCompletionPump.hpp"
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <thread>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
static void check(bool b){if(!b)std::abort();}
int main(){
    using P=OwnerCompletionPump<8>;using R=P::Result;
    P p;check(!p.sealed_and_drained());
    auto t=p.reserve();check(t.has_value());p.seal();
    check(!p.sealed_and_drained()&&!p.reserve());
    check(p.complete(*t,42)&&!p.sealed_and_drained());
    check(p.run_one(0ms,[&](auto v){check(v==42&&!p.sealed_and_drained());})==R::ran);
    check(p.sealed_and_drained()&&!p.complete(*t,0)&&!p.cancel(*t));
    P cancelled;auto c=cancelled.reserve();check(c.has_value());cancelled.seal();
    check(!cancelled.sealed_and_drained()&&cancelled.cancel(*c)&&cancelled.sealed_and_drained());
    for(unsigned round=0;round<128;++round){
        P q;auto anchor=q.reserve();check(anchor.has_value());
        std::atomic<bool> go{false};std::atomic<unsigned> accepted{0},cancelled_count{0},published{0};
        std::array<bool,17> expected{},seen{};
        auto producer=[&](unsigned id){
            while(!go.load(std::memory_order_acquire))std::this_thread::yield();
            for(unsigned i=0;i<8;++i){
                auto token=q.reserve();if(!token)continue;
                ++accepted;const auto value=1+id*8+i;
                if(i%2==0){check(q.cancel(*token));++cancelled_count;}
                else{check(q.complete(*token,value));expected[value]=true;++published;}
            }
        };
        std::thread a(producer,0),b(producer,1),stopper([&]{
            while(!go.load(std::memory_order_acquire))std::this_thread::yield();
            q.seal();
        });
        go.store(true,std::memory_order_release);a.join();b.join();stopper.join();
        check(!q.sealed_and_drained()&&!q.reserve());
        check(q.complete(*anchor,0));expected[0]=true;
        unsigned received=0;
        while(q.run_one(0ms,[&](auto v){check(v<seen.size()&&expected[v]&&!seen[v]&&!q.sealed_and_drained());seen[v]=true;++received;})==R::ran){}
        check(seen==expected&&received==published+1&&accepted==published+cancelled_count);
        check(q.sealed_and_drained()&&!q.reserve()&&!q.cancel(*anchor));
        q.seal();check(q.sealed_and_drained());
    }
    std::cout<<"OWNER_SEAL_PASS rounds=128 attempts=2048\n";
}
