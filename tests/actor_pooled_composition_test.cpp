#include "ActorPooledIoV1.hpp"
#include <cstdlib>
#include <iostream>
#include <future>
#include <chrono>
using namespace atto::host;
using namespace std::chrono_literals;
static void check(bool ok){if(!ok)std::abort();}
template<class F> static void deny(F f){bool rejected=false;try{f();}catch(const std::logic_error&){rejected=true;}check(rejected);}
int main(){
    ActorIoBufferPoolV1 pool(2,16);
    auto expect=[&](std::size_t free){auto s=pool.snapshot();check(s.capacity==2&&s.extent==16&&s.available==free&&s.leased==2-free&&s.storage_bytes==32);};
    for(unsigned mode=0;mode<4;++mode)for(unsigned round=0;round<64;++round){
        ActorRetirementLedgerV1 a(3,16),b(3,16);
        auto ah=a.begin_handler(),bh=b.begin_handler();expect(2);
        ActorPooledIoV1 x(pool,a,ah);expect(1);
        deny([&]{ActorPooledIoV1 rejected(pool,a,ah);});expect(1);
        ActorPooledIoV1 y(pool,b,bh);expect(0);
        a.close();b.close();a.finish_handler(ah);b.finish_handler(bh);
        check(x.request_cancel()&&!x.request_cancel());
        x.run([](auto& v){v[0]=42;});
        y.run([](auto& v){v[0]=17;});
        expect(0);check(!a.try_retire()&&!b.try_retire());
        std::promise<void> entered,release;auto in=entered.get_future(),out=release.get_future();
        auto task=std::async(std::launch::async,[&]{return x.settle([&](auto& v,auto e){
            check(!e&&v[0]==42);entered.set_value();check(out.wait_for(5s)==std::future_status::ready);
            check(v[0]==42);if(mode&1)throw std::runtime_error("callback");
        });});
        check(in.wait_for(5s)==std::future_status::ready);
        expect(0);check(a.retirement_debt().handlers==1&&a.io_budget().used==16&&!a.try_retire());
        if(mode&2){check(!y.settle([](auto& v,auto e){check(!e&&v[0]==17);}));expect(1);check(b.try_retire());}
        deny([&]{x.settle([](auto&,auto){});});
        release.set_value();check(bool(task.get())==bool(mode&1));
        check(a.try_retire());
        if(!(mode&2)){expect(1);check(!b.try_retire());check(!y.settle([](auto& v,auto e){check(!e&&v[0]==17);}));check(b.try_retire());}
        expect(2);
        ActorRetirementLedgerV1 fresh(3,32);auto h=fresh.begin_handler();
        ActorPooledIoV1 p(pool,fresh,h),q(pool,fresh,h);expect(0);
        auto zero=[](auto& v){for(std::size_t j=0;j<v.size();++j)check(v[j]==0);};
        p.run(zero);q.run(zero);
        check(!p.settle([](auto&,auto){}));check(!q.settle([](auto&,auto){}));expect(2);
        fresh.close();fresh.finish_handler(h);check(fresh.try_retire());
    }
    check(!pool.release_storage());
    // Closing the shared pool does not retire a charged actor obligation.
    ActorRetirementLedgerV1 ledger(2,16);auto h=ledger.begin_handler();
    ActorPooledIoV1 w(pool,ledger,h);pool.close();
    auto s=pool.snapshot();check(s.closed&&!s.drained()&&s.leased==1&&!pool.release_storage());
    deny([&]{ActorPooledIoV1 rejected(pool,ledger,h);});
    ledger.close();ledger.finish_handler(h);w.run([](auto& v){v[0]=9;});
    check(!w.settle([&](auto& v,auto e){check(!e&&v[0]==9&&!pool.snapshot().drained()&&!pool.release_storage()&&!ledger.try_retire());}));
    s=pool.snapshot();check(s.closed&&s.drained()&&s.storage_bytes==32&&ledger.try_retire());
    check(pool.release_storage()&&pool.release_storage());
    s=pool.snapshot();check(s.closed&&s.drained()&&s.capacity==2&&s.extent==16&&s.storage_bytes==0);
    ActorRetirementLedgerV1 peer(2,16);auto ph=peer.begin_handler();
    deny([&]{ActorPooledIoV1 rejected(pool,peer,ph);});check(peer.io_budget().used==0);
    peer.close();peer.finish_handler(ph);check(peer.try_retire());
    // Abandonment after access ends returns the lease but strands logical debt.
    for(unsigned i=0;i<128;++i){
        ActorIoBufferPoolV1 p(1,16);ActorRetirementLedgerV1 l(2,16);auto h=l.begin_handler();
        {ActorPooledIoV1 work(p,l,h);work.run([](auto& v){v[0]=42;});p.close();l.close();l.finish_handler(h);
         check(!p.release_storage()&&!l.try_retire());}
        check(p.snapshot().drained()&&p.release_storage()&&p.snapshot().storage_bytes==0);
        check(l.io_budget().used==16&&!l.try_retire());
    }
    std::cout<<"NATIVE_POOL_RELEASE_COMPOSITION_PASS stranded=128\n";
    std::cout<<"POOLED_COMPOSITION_PASS cases=256 guest=no\n";
}
