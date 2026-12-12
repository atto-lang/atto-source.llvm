#include "OwnerCompletionPump.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <limits>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
static void check(bool ok){if(!ok)std::abort();}
template<class S> static void inv(S s){
    check(s.running<=1&&s.free<=s.capacity&&s.reserved<=s.capacity&&s.ready<=s.capacity&&s.retired<=s.capacity);
    check(s.capacity==s.free+s.reserved+s.ready+s.running+s.retired);
    check(s.drained==(s.sealed&&s.reserved+s.ready+s.running==0));
}
template<class P> static void expect(P& p,std::size_t f,std::size_t r,std::size_t q,std::size_t a,std::size_t x,bool sealed,bool drained){
    auto s=p.resource_snapshot();inv(s);
    check(s.free==f&&s.reserved==r&&s.ready==q&&s.running==a&&s.retired==x&&s.sealed==sealed&&s.drained==drained);
}
int main(){
    using P=OwnerCompletionPump<2>;
    P p(std::numeric_limits<std::uint64_t>::max()-1);
    expect(p,2,0,0,0,0,false,false);
    auto a=p.reserve(),b=p.reserve();check(a.has_value()&&b.has_value());
    expect(p,0,2,0,0,0,false,false);
    check(p.cancel(*a));expect(p,0,1,0,0,1,false,false);
    check(p.complete(*b,7));expect(p,0,0,1,0,1,false,false);
    p.seal();expect(p,0,0,1,0,1,true,false);
    check(p.run_one(0ms,[&](auto v){check(v==7);expect(p,0,0,0,1,1,true,false);})==P::Result::ran);
    expect(p,0,0,0,0,2,true,true);
    P exhausted(std::numeric_limits<std::uint64_t>::max());expect(exhausted,0,0,0,0,2,false,false);
    using Q=OwnerCompletionPump<8>;
    for(int round=0;round<32;++round){
        Q q;auto anchor=q.reserve();check(anchor.has_value());
        std::atomic<bool> go{false};
        auto producer=[&]{
            while(!go.load(std::memory_order_acquire))std::this_thread::yield();
            for(int i=0;i<1024;++i){
                auto t=q.reserve();if(t)check(q.cancel(*t));
                inv(q.resource_snapshot());
            }
        };
        std::thread x(producer),y(producer);
        go.store(true,std::memory_order_release);
        for(int i=0;i<1024;++i){
            if(i==512)q.seal();
            auto s=q.resource_snapshot();inv(s);check(!s.drained&&s.reserved>=1);
        }
        x.join();y.join();
        expect(q,7,1,0,0,0,true,false);
        check(q.complete(*anchor,1));
        check(q.run_one(0ms,[&](auto v){check(v==1);expect(q,7,0,0,1,0,true,false);})==Q::Result::ran);
        expect(q,8,0,0,0,0,true,true);
    }
    std::cout<<"NATIVE_SNAPSHOT_PASS samples=98304 rounds=32\n";
}
