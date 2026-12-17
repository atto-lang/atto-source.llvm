#include "ActorPooledIoV1.hpp"
#include <future>
#include <iostream>
#include <thread>
#include <string>
#include <optional>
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
    // Unused pools cannot authorize even a closed empty ledger.
    {ActorIoBufferPoolV1 p(1,1);ActorRetirementLedgerV1 l(1);p.close();l.close();check(p.release_storage()&&!p.try_retire_after_storage_release(l)&&!l.stats().retired);}
    for(unsigned i=0;i<128;++i){
        ActorIoBufferPoolV1 p(2,8);ActorRetirementLedgerV1 a(3,16),b(3,16);auto h=a.begin_handler(),k=b.begin_handler();
        bool denied=false;try{ActorPooledIoV1 foreign(p,b,h);}catch(const std::logic_error& e){denied=std::string(e.what())=="obligation";}check(denied);
        {ActorPooledIoV1 w(p,a,h);w.run([](auto& v){v[0]=42;});check(!w.settle([](auto& v,auto e){check(!e&&v[0]==42);}));}
        if(i&1){ActorPooledIoV1 w(p,b,k);w.run([](auto&){});check(!w.settle([](auto&,auto e){check(!e);}));}
        a.close();b.close();a.finish_handler(h);b.finish_handler(k);p.close();check(p.release_storage());
        check(!p.try_retire_after_storage_release(b)&&!b.stats().retired);
        check(p.try_retire_after_storage_release(a)==!(i&1));check(a.stats().retired==!(i&1));
        check(a.try_retire()&&b.try_retire());
    }
    // Same object storage, different ledger identity: retained token prevents ABA.
    {ActorIoBufferPoolV1 p(1,1);std::optional<ActorRetirementLedgerV1> l;
     l.emplace(2,1);auto h=l->begin_handler();{ActorPooledIoV1 w(p,*l,h);w.run([](auto&){});check(!w.settle([](auto&,auto e){check(!e);}));}
     l->finish_handler(h);l->close();p.close();check(p.release_storage()&&p.try_retire_after_storage_release(*l));
     l.reset();l.emplace(1);l->close();check(!p.try_retire_after_storage_release(*l)&&!l->stats().retired);}
    std::cout<<"NATIVE_POOL_ASSOCIATION_PASS|cases=128|aba=1\n";
    std::cout<<"NATIVE_POOL_RELEASE_PASS|cases=256\n";
}
