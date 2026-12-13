#include "ActorPooledIoV1.hpp"
#include <future>
#include <iostream>
#include <thread>
#include <string>
using namespace atto::host;
void check(bool b){if(!b)throw std::logic_error("release invariant");}
int main(){
    for(unsigned i=0;i<256;++i){
        ActorIoBufferPoolV1 p(2,8);ActorRetirementLedgerV1 l(3,16);auto h=l.begin_handler();ActorPooledIoV1 w(p,l,h);
        check(p.snapshot().storage_bytes==16&&!p.release_storage()&&!p.try_retire_after_storage_release(l));p.close();l.close();w.run([](auto& b){b[0]=42;});
        std::promise<void> entered,release;auto gate=release.get_future();
        auto done=std::async(std::launch::async,[&]{return w.settle([&](auto& b,auto e){entered.set_value();gate.wait();check(!e&&b[0]==42);});});
        entered.get_future().wait();const bool rejected=!p.release_storage()&&!p.try_retire_after_storage_release(l);release.set_value();check(!done.get()&&rejected);
        check(p.release_storage()&&p.release_storage());auto s=p.snapshot();check(s.capacity==2&&s.extent==8&&s.available==2&&s.storage_bytes==0&&p.drain_status().drained());
        check(!p.try_retire_after_storage_release(l)&&!l.stats().retired);l.finish_handler(h);
        check(p.try_retire_after_storage_release(l)&&p.try_retire_after_storage_release(l));
        bool denied=false;try{ActorPooledIoV1 next(p,l,h);}catch(const std::logic_error& e){denied=std::string(e.what())=="pool closed";}check(denied);
    }
    // Pool storage can be released before ledger closure, but not retired by the combined gate.
    {ActorIoBufferPoolV1 p(1,1);ActorRetirementLedgerV1 l(1);p.close();check(p.release_storage()&&!p.try_retire_after_storage_release(l));l.close();check(p.try_retire_after_storage_release(l));}
    std::cout<<"NATIVE_POOL_RELEASE_PASS|cases=256\n";
}
