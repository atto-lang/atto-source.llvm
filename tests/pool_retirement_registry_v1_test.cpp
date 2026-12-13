#include "PoolRetirementRegistryV1.hpp"
#include <future>
#include <iostream>

using namespace atto::host;
static void check(bool ok){if(!ok)throw std::runtime_error("registry invariant");}
template<class F> static void deny(F f){
    bool caught=false;try{f();}catch(const std::logic_error&){caught=true;}check(caught);
}
static void settle(ActorPooledIoV1& w){w.run([](auto& b){b[0]=42;});check(!w.settle([](auto& b,auto e){check(!e&&b[0]==42);}));}
int main(){
    unsigned cases=0,completions=0,races=0;
    for(unsigned mode=0;mode<16;++mode)for(unsigned repeat=0;repeat<4;++repeat){
        PoolRetirementRegistryV1 r(3,24,8,16),peer(3,24,8,16);
        auto p=r.register_pool(1,8),q=r.register_pool(1,8);r.register_pool(1,8);
        auto h=r.begin_handler(),ph=peer.begin_handler();auto foreign=peer.register_pool(1,8);
        deny([&]{r.launch(foreign,h);});deny([&]{r.launch(p,ph);});deny([&]{r.register_pool(1,1);});
        auto a=r.launch(p,h),b=r.launch(q,h);ActorPooledIoV1* work[]={a.get(),b.get()};
        check(!r.try_retire()&&r.close()&&!r.close());
        deny([&]{r.begin_handler();});deny([&]{r.launch(p,h);});deny([&]{r.register_pool(1,1);});
        check(work[(mode>>3)&1]->request_cancel());check(!work[(mode>>3)&1]->request_cancel());
        check(!r.try_retire());auto s=r.snapshot();
        check(s.pools[0].storage_bytes==8&&s.pools[1].storage_bytes==8&&s.pools[2].storage_bytes==0);
        for(unsigned turn=0;turn<2;++turn){
            unsigned i=(mode&1)?1-turn:turn;auto& w=*work[i];
            w.run([&](auto& buf){buf[0]=static_cast<std::uint8_t>(17+i);});
            std::promise<void> entered,release;auto observed=entered.get_future();auto gate=release.get_future();
            bool fail=(mode&(2u<<i))!=0;
            auto result=std::async(std::launch::async,[&]{return w.settle([&](auto& buf,auto error){
                entered.set_value();gate.wait();check(!error&&buf[0]==17+i);
                if(fail)throw std::invalid_argument("callback fault");
            });});
            observed.wait();
            bool held=!r.try_retire();auto snap=r.snapshot();
            bool duplicate=false;try{w.settle([](auto&,auto){});}catch(const std::logic_error&){duplicate=true;}
            release.set_value();auto failure=result.get();
            check(held&&duplicate&&snap.pools[i].leased==1&&snap.debt.used_bytes>=8);
            if(fail){check(bool(failure));try{std::rethrow_exception(failure);}catch(const std::invalid_argument& e){check(std::string(e.what())=="callback fault");}}
            else check(!failure);
            ++completions;
        }
        check(!r.try_retire());s=r.snapshot();check(s.debt.used_bytes==0);
        for(auto& pool:s.pools)check(pool.storage_bytes==0);
        r.finish_handler(h);check(r.try_retire()&&r.try_retire()&&!peer.snapshot().retired);
        peer.finish_handler(ph);peer.close();check(peer.try_retire());++cases;
    }
    for(unsigned i=0;i<64;++i){
        PoolRetirementRegistryV1 r(1,8,2,8);auto p=r.register_pool(1,8);auto h=r.begin_handler();
        std::promise<void> start;auto gate=start.get_future().share();
        auto admission=std::async(std::launch::async,[&]{gate.wait();try{return r.launch(p,h);}catch(const std::logic_error&){return std::unique_ptr<ActorPooledIoV1>{};}});
        auto closer=std::async(std::launch::async,[&]{gate.wait();return r.close();});
        start.set_value();auto w=admission.get();check(closer.get());
        check(!r.try_retire());deny([&]{r.launch(p,h);});
        if(w)settle(*w);
        r.finish_handler(h);check(r.try_retire());++races;
    }
    PoolRetirementRegistryV1 bounded(2,24,4,24);
    deny([&]{bounded.register_pool(2,13);});check(bounded.snapshot().reserved_bytes==0);
    bounded.register_pool(2,12);deny([&]{bounded.register_pool(1,1);});bounded.close();check(bounded.try_retire());
    PoolRetirementRegistryV1 sealed(2,24,4,24);sealed.register_pool(1,8);
    sealed.close();deny([&]{sealed.register_pool(1,8);});
    check(sealed.try_retire());deny([&]{sealed.register_pool(1,8);});
    check(sealed.snapshot().pools.size()==1&&sealed.snapshot().reserved_bytes==8);
    // Abandoning a host worker returns its storage lease but not ledger authority.
    PoolRetirementRegistryV1 abandoned(1,8,2,8);auto p=abandoned.register_pool(1,8);auto h=abandoned.begin_handler();
    {auto w=abandoned.launch(p,h);}
    abandoned.finish_handler(h);abandoned.close();check(!abandoned.try_retire()&&abandoned.snapshot().debt.used_bytes==8);
    check(cases==64&&completions==128&&races==64);
    std::cout<<"NATIVE_MULTIPOOL_PASS cases=64 completions=128 close_races=64 abandoned_debt=1\n";
}
