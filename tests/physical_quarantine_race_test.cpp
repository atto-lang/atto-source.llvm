// HOST_ONLY: actual registry API, concurrent trusted receipt observations.
// No actual device join, compiler lowering or scheduler authority.
#include "PoolRetirementRegistryV1.hpp"
#include <future>
#include <iostream>
#include <optional>
#include <stdexcept>
using R=atto::host::PoolRetirementRegistryV1;
static void check(bool ok){if(!ok)throw std::runtime_error("quarantine race invariant");}
static void race(bool same,unsigned mode){
    R r(1,8,2,8,2),foreign(1,8,2,8,1);
    auto old=r.enroll_physical().value();check(r.settle_physical(old));
    auto target=r.enroll_physical().value(),peer=r.enroll_physical().value();
    auto outsider=foreign.enroll_physical().value();
    if(same)check(r.cancel_physical(target));
    auto qticket=same?target:peer;
    if(same)check(r.close());
    std::promise<void> go,first;auto start=go.get_future().share(),ordered=first.get_future().share();
    auto q=std::async(std::launch::async,[&]{
        start.wait();if(mode==2)ordered.wait();
        bool result=r.quarantine_physical(qticket);
        if(mode==1)first.set_value();
        return result;
    });
    auto s=std::async(std::launch::async,[&]{
        start.wait();if(mode==1)ordered.wait();
        bool result=r.settle_physical(target);
        if(mode==2)first.set_value();
        return result;
    });
    go.set_value();
    check(!r.settle_physical(old)&&!r.settle_physical(outsider));
    check(!r.try_retire());
    bool quarantined=q.get(),settled=s.get();
    auto snap=r.snapshot();
    if(same){
        check(quarantined!=settled&&snap.physical_live==1);
        check(snap.physical_quarantine==std::size_t(quarantined)&&snap.physical_failed==quarantined);
        check(!r.settle_physical(target)&&r.settle_physical(peer)==settled);
        check(r.try_retire()==settled);
    }else{
        check(quarantined&&snap.physical_failed&&snap.physical_quarantine==1);
        check(snap.physical_live==std::size_t(!settled));
        check(!r.settle_physical(target)&&!r.enroll_physical());
        check(r.close()&&!r.try_retire());
    }
    if(mode==1)check(quarantined&&!settled);
    if(mode==2)check(settled&&quarantined!=same);
    check(!r.enroll_physical());
    foreign.close();check(foreign.settle_physical(outsider)&&foreign.try_retire());
}
int main(){
    for(bool same:{false,true}){
        race(same,1);race(same,2);
        for(unsigned i=0;i<128;++i)race(same,0);
    }
    // Same wrapper address, different opaque registry identity.
    std::optional<R> r(std::in_place,1,8,2,8,1);
    const auto* addr=&*r;
    auto old=r->enroll_physical().value();check(r->settle_physical(old));
    r->close();check(r->try_retire());r.reset();r.emplace(1,8,2,8,1);
    check(addr==&*r);
    auto fresh=r->enroll_physical().value();
    check(!r->settle_physical(old)&&!r->quarantine_physical(old)&&!r->cancel_physical(old));
    r->close();check(!r->try_retire()&&r->settle_physical(fresh)&&r->try_retire());
    std::cout<<"NATIVE_QUARANTINE_RACE_PASS races=256 directed=4 same_address=1\n";
}
