#include "OwnerCompletionPump.hpp"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
static void check(bool ok){if(!ok)std::abort();}
static void unexpected(std::uint64_t){std::abort();}
int main(){
    using P=OwnerCompletionPump<1>;
    P immediate;
    check(immediate.run_one(0ms,unexpected)==P::Result::timeout);
    check(immediate.run_one(-1ms,unexpected)==P::Result::timeout);
    auto a=immediate.reserve();check(a.has_value());
    check(immediate.run_one(0ms,unexpected)==P::Result::timeout);
    check(immediate.complete(*a,42));
    check(immediate.run_one(std::chrono::milliseconds::max(),[&](auto v){
        check(v==42&&!immediate.can_dispatch_here());
        check(immediate.run_one(std::chrono::milliseconds::max(),unexpected)==P::Result::busy);
    })==P::Result::ran);
    immediate.seal();
    check(immediate.run_one(std::chrono::milliseconds::max(),unexpected)==P::Result::drained);
    std::size_t cases=0;
    for(unsigned mode=0;mode<4;++mode)for(unsigned round=0;round<128;++round){
        P p;auto t=p.reserve();check(t.has_value());
        if(mode<2)p.seal();
        std::atomic<bool> go{false};
        std::thread producer([&]{
            while(!go.load(std::memory_order_acquire))std::this_thread::yield();
            if(mode%2==0){check(p.complete(*t,round));check(!p.complete(*t,999));}
            else{check(p.cancel(*t));check(!p.cancel(*t));}
            if(mode>=2)p.seal();
        });
        go.store(true,std::memory_order_release);
        unsigned calls=0;
        auto result=p.run_one(3s,[&](auto v){
            ++calls;check(v==round);auto s=p.resource_snapshot();
            check(s.running==1&&!s.drained&&s.free==0&&s.ready==0&&s.reserved==0);
        });
        producer.join();
        check(mode%2==0?(result==P::Result::ran&&calls==1):(result==P::Result::drained&&calls==0));
        auto s=p.resource_snapshot();check(s.sealed&&s.drained&&s.free==1&&s.running==0&&s.ready==0&&s.reserved==0);
        check(p.run_one(0ms,unexpected)==P::Result::drained);
        check(!p.reserve().has_value());++cases;
    }
    std::cout<<"NATIVE_OWNER_WAIT_PREDICATE_PASS cases="<<cases<<" guest=no\n";
}
