// Actual coherent fence accounting; no allocator-byte or weak-reference claim.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <atomic>
#include <barrier>
#include <cstdlib>
#include <iostream>
#include <thread>
using F=oreslang::runtime::NativeSelectContinuationFence<2>;
static void need(bool v){if(!v)std::abort();}
static void invariant(F::ResourceSnapshot s){
    need(s.generation>0&&s.pending<=2&&s.executing<=2&&s.available<=2);
    need(s.pending+s.executing+s.available==2);
    need(!s.closed||s.pending==0);
    need(s.retirement_ready==(s.closed&&s.pending==0&&s.executing==0));
}
int main(){
    F f;
    auto s=f.resource_snapshot();invariant(s);need(s.available==2&&!s.closed);
    auto t=f.register_continuation(1);
    s=f.resource_snapshot();invariant(s);need(s.pending==1&&s.available==1);
    auto a=f.try_claim(t);
    s=f.resource_snapshot();invariant(s);need(s.executing==1&&s.pending==0);
    auto b=f.try_retain_external(1);
    s=f.resource_snapshot();invariant(s);need(s.executing==2&&s.available==0);
    need(f.close());s=f.resource_snapshot();invariant(s);need(s.closed&&!s.retirement_ready);
    need(a.close()&&b.close());s=f.resource_snapshot();invariant(s);need(s.retirement_ready);
    constexpr unsigned rounds=64, samples=1024;
    for(unsigned r=0;r<rounds;++r){
        F live;std::barrier gate(3);
        std::atomic<unsigned> finished{0};
        auto worker=[&]{gate.arrive_and_wait();for(unsigned i=0;i<samples;++i){
            auto lease=live.try_retain_external(1);
            if(lease.valid())need(lease.close());
        }finished.fetch_add(1);};
        std::thread x(worker),y(worker);
        gate.arrive_and_wait();
        for(unsigned i=0;i<samples;++i){
            if(i==samples/2)need(live.close());
            invariant(live.resource_snapshot());
        }
        x.join();y.join();need(finished==2);
        s=live.resource_snapshot();invariant(s);need(s.retirement_ready);
    }
    std::cout<<"COHERENT_SNAPSHOT_PASS concurrent_samples="<<rounds*samples<<" directed=6\n";
}
