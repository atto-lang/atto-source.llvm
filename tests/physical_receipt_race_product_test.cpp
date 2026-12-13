#include "PoolRetirementRegistryV1.hpp"
#include <array>
#include <future>
#include <iostream>
#include <stdexcept>
using R=atto::host::PoolRetirementRegistryV1;
static void need(bool b){if(!b)throw std::runtime_error("receipt race invariant");}
int main(){
    unsigned races=0;
    for(unsigned round=0;round<256;++round){
        R r(1,8,2,8,2);
        auto old=r.enroll_physical().value();need(r.settle_physical(old));
        auto t=r.enroll_physical().value(),peer=r.enroll_physical().value();
        r.close();
        std::promise<void> go;auto start=go.get_future().share();
        auto cancel=std::async(std::launch::async,[&]{start.wait();return r.cancel_physical(t);});
        auto settle=std::async(std::launch::async,[&]{start.wait();return r.settle_physical(t);});
        auto quarantine=std::async(std::launch::async,[&]{start.wait();return r.quarantine_physical(t);});
        go.set_value();bool c=cancel.get(),s=settle.get(),q=quarantine.get();
        need(s!=q);need(!r.settle_physical(old));need(!r.try_retire());
        auto snap=r.snapshot();
        need(snap.physical_live==1&&snap.physical_cancelled==0&&snap.physical_quarantine==unsigned(q)&&snap.physical_failed==q);
        need(!r.cancel_physical(t)&&!r.settle_physical(t)&&!r.quarantine_physical(t));
        need(r.settle_physical(peer)==s);need(r.try_retire()==s);
        (void)c;++races;
    }
    need(races==256);
    std::cout<<"PHYSICAL_RACE_PRODUCT_PASS races=256 stale=256 peer=256\n";
}
