#include "ActorPooledIoV1.hpp"
#include <future>
#include <iostream>
#include <optional>
#include <stdexcept>

using namespace atto::host;
static void check(bool ok){if(!ok)throw std::runtime_error("pool association invariant");}
template<class F> static void denied(F f){
    bool caught=false;try{f();}catch(const std::logic_error&){caught=true;}check(caught);
}
static void settle(ActorPooledIoV1& work){
    work.run([](auto& b){check(b[0]==0);b[0]=42;});
    check(!work.settle([](auto& b,auto error){check(!error&&b[0]==42);}));
}
static void once(ActorIoBufferPoolV1& pool,ActorRetirementLedgerV1& ledger,
                 const ActorRetirementLedgerV1::Ticket& handler){
    ActorPooledIoV1 w(pool,ledger,handler);settle(w);
}
int main(){
    unsigned cases=0;
    for(unsigned mode=0;mode<8;++mode)for(unsigned round=0;round<32;++round){
        ActorIoBufferPoolV1 pool(2,16);
        ActorRetirementLedgerV1 a(3,32),b(3,(mode==1||mode==2)?0:32);
        auto ah=a.begin_handler(),bh=b.begin_handler();
        if(mode==1)denied([&]{once(pool,b,bh);});
        if(mode==3||mode==4){
            std::promise<void> start;auto gate=start.get_future().share();
            auto first=std::async(std::launch::async,[&]{gate.wait();once(pool,a,ah);});
            auto second=std::async(std::launch::async,[&]{
                gate.wait();if(mode==4)once(pool,b,bh);else once(pool,a,ah);
            });
            start.set_value();first.get();second.get();
        }else if(mode!=0){
            once(pool,a,ah);
            if(mode==2)denied([&]{once(pool,b,bh);});
            if(mode==5||mode==6)once(pool,b,bh);
            if(mode==6||mode==7)once(pool,a,ah);
        }
        const bool exclusive=mode==1||mode==2||mode==3||mode==7;
        check(pool.available()==2);
        a.close();a.finish_handler(ah);b.close();b.finish_handler(bh);
        check(!pool.try_retire_after_storage_release(a));
        pool.close();check(pool.release_storage()&&pool.release_storage());
        check(!pool.try_retire_after_storage_release(b)&&!b.stats().retired);
        check(pool.try_retire_after_storage_release(a)==exclusive);
        check(a.stats().retired==exclusive);
        check(pool.try_retire_after_storage_release(a)==exclusive);
        check(a.try_retire()&&b.try_retire());
        ++cases;
    }
    // Reconstruct a ledger in the same optional storage: addresses are not identities.
    for(unsigned round=0;round<64;++round){
        ActorIoBufferPoolV1 pool(1,16);
        std::optional<ActorRetirementLedgerV1> ledger;
        ledger.emplace(2,16);
        {
            auto h=ledger->begin_handler();once(pool,*ledger,h);
            ledger->close();ledger->finish_handler(h);check(ledger->try_retire());
        }
        ledger.reset();ledger.emplace(2,16);ledger->close();
        pool.close();check(pool.release_storage());
        check(!pool.try_retire_after_storage_release(*ledger)&&!ledger->stats().retired);
        check(ledger->try_retire());
    }
    check(cases==256);
    std::cout<<"NATIVE_POOL_ASSOCIATION_PASS cases=256 identity_reuse=64 guest=no\n";
}
