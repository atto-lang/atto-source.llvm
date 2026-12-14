#include "PoolRetirementRegistryV1.hpp"
#include <array>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
using R=atto::host::PoolRetirementRegistryV1;
static void need(bool b){if(!b)throw std::runtime_error("receipt race invariant");}

// Same two obligations as the Rust/Cranelift observer contract.
// A trusted receipt can settle while a callback independently retains its lease.
static void observer_races(){
    for(unsigned round=0;round<128;++round){
        R r(1,8,2,8,1);
        auto p=r.register_pool(1,8);auto h=r.begin_handler();
        auto ticket=r.enroll_physical().value();auto w=r.launch(p,h);
        w->run([](auto& b){b[0]=42;});
        r.close();r.finish_handler(h);
        std::promise<void> entered,release;auto seen=entered.get_future();auto hold=release.get_future();
        auto callback=std::async(std::launch::async,[&]{return w->settle([&](auto& b,auto e){
            entered.set_value();hold.wait();need(!e&&b[0]==42);
        });});
        try{
            need(seen.wait_for(std::chrono::seconds(5))==std::future_status::ready);
            need(r.settle_physical(ticket));need(!r.try_retire());
            auto s=r.snapshot();
            need(!s.retired&&s.debt.used_bytes==8&&s.pools[0].leased==1&&s.pools[0].storage_bytes==8);
            need(!s.physical_live&&!s.physical_cancelled&&!s.physical_quarantine&&!s.physical_failed);
        }catch(...){release.set_value();callback.wait();throw;}
        release.set_value();need(!callback.get());need(r.try_retire());
        auto s=r.snapshot();need(s.retired&&!s.debt.used_bytes&&!s.pools[0].storage_bytes);
        need(!r.settle_physical(ticket));
    }
    for(bool quarantine:{false,true})for(unsigned round=0;round<128;++round){
        R r(1,8,2,8,1);auto ticket=r.enroll_physical().value();
        need(r.cancel_physical(ticket));r.close();need(!r.try_retire());
        std::promise<void> go;auto start=go.get_future().share();
        auto terminal=std::async(std::launch::async,[&]{start.wait();return quarantine?r.quarantine_physical(ticket):r.settle_physical(ticket);});
        auto observer=std::async(std::launch::async,[&]{start.wait();bool done=r.try_retire();
            if(done){auto s=r.snapshot();need(s.retired&&!s.physical_live&&!s.physical_cancelled&&!s.physical_quarantine&&!s.physical_failed);}
            return done;});
        go.set_value();need(terminal.get());bool observed=observer.get();
        if(quarantine)need(!observed);
        need(r.try_retire()==!quarantine&&r.try_retire()==!quarantine&&r.snapshot().retired==!quarantine);
        need(!r.settle_physical(ticket)&&!r.quarantine_physical(ticket));
    }
    std::cout<<"RETIREMENT_OBSERVER_PASS callback=128 terminal=256\n";
}

int main(){
    observer_races();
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
