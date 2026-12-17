// HOST_ONLY: actual registry allocator failpoints and payload reclamation.
#include "PoolRetirementRegistryV1.hpp"
#include <cstdlib>
#include <new>
#include <array>
#include <iostream>
#include <stdexcept>
using R=atto::host::PoolRetirementRegistryV1;
namespace {
struct Tracker {
    bool armed=false;
    std::size_t left=0,attempts=0,live=0,payload_live=0;
    std::array<void*,32> pointers{};
    std::array<std::size_t,32> sizes{};
};
thread_local Tracker tracker;
constexpr std::size_t extent=123457, slots=3;
void check(bool ok){if(!ok)throw std::runtime_error("pool allocation rollback invariant");}
void arm(std::size_t n){check(!tracker.armed&&!tracker.live);tracker=Tracker{};tracker.armed=true;tracker.left=n;}
void disarm(){tracker.armed=false;}
}
[[gnu::noinline]] void* operator new(std::size_t n) {
    if(tracker.armed){
        ++tracker.attempts;
        if(tracker.left==0){tracker.armed=false;throw std::bad_alloc();}
        --tracker.left;
    }
    auto* p=std::malloc(n?n:1);
    if(!p)throw std::bad_alloc();
    if(tracker.armed){
        for(std::size_t i=0;i<tracker.pointers.size();++i)if(!tracker.pointers[i]){
            tracker.pointers[i]=p;tracker.sizes[i]=n;++tracker.live;
            if(n==extent*slots)++tracker.payload_live;
            return p;
        }
        std::abort();
    }
    return p;
}
[[gnu::noinline]] void operator delete(void* p) noexcept {
    if(p)for(std::size_t i=0;i<tracker.pointers.size();++i)if(tracker.pointers[i]==p){
        if(tracker.sizes[i]==extent*slots)--tracker.payload_live;
        tracker.pointers[i]=nullptr;--tracker.live;break;
    }
    std::free(p);
}
void operator delete(void* p,std::size_t) noexcept {::operator delete(p);}
int main(){
    unsigned failures=0,launch_failures=0,successes=0,joined=0,quarantined=0;
    for(bool quarantine:{false,true})for(std::size_t fail=0;fail<4;++fail){
        {
            R r(2,extent*slots+8,5,extent*slots+8,1);
            auto ticket=r.enroll_physical().value();
            check(r.cancel_physical(ticket));
            auto peer=r.register_pool(1,8);auto h=r.begin_handler();
            auto peer_work=r.launch(peer,h);peer_work->run([](auto& b){b[0]=73;});
            arm(fail);
            bool failed=false;
            try{(void)r.register_pool(slots,extent);}catch(const std::bad_alloc&){failed=true;}
            disarm();
            check(failed&&tracker.attempts==fail+1&&tracker.live==0&&tracker.payload_live==0);
            auto s=r.snapshot();
            check(s.pools.size()==1&&s.reserved_bytes==8&&s.debt.used_bytes==8&&s.pools[0].leased==1);
            ++failures;
            // Retry the same registration; the previous failure must not consume capacity.
            arm(32);
            auto p=r.register_pool(slots,extent);
            disarm();
            check(tracker.attempts>=4&&tracker.payload_live==1);
            ++successes;
            auto before=r.snapshot();
            // Work allocation is fallible before any lease or debt is published.
            bool launch_failed=false;
            // Existing tracked registration allocations are still live; arm only the failure counter.
            tracker.armed=true;tracker.left=0;tracker.attempts=0;
            try{(void)r.launch(p,h);}catch(const std::bad_alloc&){launch_failed=true;}
            disarm();
            auto after=r.snapshot();
            check(launch_failed&&tracker.attempts==1&&after.debt.used_bytes==before.debt.used_bytes&&after.pools[1].available==slots);
            ++launch_failures;
            auto w=r.launch(p,h);w->run([](auto& b){check(b.size()==extent&&b[0]==0);b[0]=19;});
            check(r.close());r.finish_handler(h);
            check(!r.try_retire()&&tracker.payload_live==1);
            check(!peer_work->settle([](auto& b,auto e){check(!e&&b[0]==73);}));
            check(!r.try_retire()&&tracker.payload_live==1);
            check(!w->settle([&](auto& b,auto e){check(!e&&b[0]==19&&!r.try_retire()&&tracker.payload_live==1);}));
            // Real allocator release is not sufficient authority to retire the registry.
            check(!r.try_retire()&&tracker.payload_live==0);
            auto tail=r.snapshot();
            check(!tail.retired&&tail.debt.used_bytes==0&&tail.physical_cancelled==1&&tail.pools[1].storage_bytes==0);
            if(quarantine){
                check(r.quarantine_physical(ticket));
                check(!r.settle_physical(ticket)&&!r.try_retire());
                tail=r.snapshot();check(tail.physical_failed&&tail.physical_quarantine==1&&!tail.retired);
                ++quarantined;
            }else{
                check(r.settle_physical(ticket)&&!r.settle_physical(ticket));
                check(!r.quarantine_physical(ticket)&&r.try_retire());
                check(r.try_retire()&&tracker.payload_live==0);
                ++joined;
            }
        }
        check(tracker.live==0&&tracker.payload_live==0);
    }
    check(failures==8&&launch_failures==8&&successes==8&&joined==4&&quarantined==4);
    std::cout<<"POOL_ALLOC_ROLLBACK_PASS registration_failpoints=8 launch_failpoints=8 reclaimed_payloads=8 physical_settled=4 quarantined=4\n";
}
