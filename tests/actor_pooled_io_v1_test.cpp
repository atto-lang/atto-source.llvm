#include "ActorPooledIoV1.hpp"
#include <cstdlib>
#include <iostream>
#include <new>
#include <thread>
#include <future>
#include <poll.h>
#include <unistd.h>
using namespace atto::host;
static std::atomic<std::size_t> allocations{0};
void* operator new(std::size_t n){if(auto* p=std::malloc(n?n:1)){++allocations;return p;}throw std::bad_alloc();}
void operator delete(void* p) noexcept {std::free(p);}
void operator delete(void* p,std::size_t) noexcept {std::free(p);}
void check(bool ok){if(!ok)throw std::logic_error("pool invariant");}
template<class F> void deny(F f){try{f();}catch(const std::logic_error&){return;}throw std::logic_error("expected denial");}
int main(){
    ActorIoBufferPoolV1 pool(1,16);ActorRetirementLedgerV1 l(2,16);auto h=l.begin_handler();
    const auto before=allocations.load();
    for(unsigned i=0;i<65536;++i){
        ActorPooledIoV1 w(pool,l,h);check(pool.available()==0&&l.io_budget().used==16);
        w.run([](auto& v){for(std::size_t j=0;j<v.size();++j)check(v[j]==0);v[0]=42;});
        check(pool.available()==0&&l.io_budget().used==16);
        check(!w.settle([](auto& v,auto e){check(!e&&v[0]==42);}));
        check(pool.available()==1&&l.io_budget().used==0);
    }
    check(allocations.load()==before);l.close();l.finish_handler(h);check(l.try_retire());
    // Failed admission returns the pool lease, including wrong-ledger identity.
    ActorRetirementLedgerV1 a(2,15),b(2,16);auto ah=a.begin_handler(),bh=b.begin_handler();
    deny([&]{ActorPooledIoV1 w(pool,a,ah);});deny([&]{ActorPooledIoV1 w(pool,b,ah);});check(pool.available()==1);
    for(unsigned i=0;i<128;++i){
        int fd[2];check(::pipe(fd)==0);ActorRetirementLedgerV1 ledger(2,16);auto handler=ledger.begin_handler();ActorPooledIoV1 work(pool,ledger,handler);
        std::promise<void> entered;auto ready=entered.get_future();
        auto worker=std::async(std::launch::async,[&]{work.run([&](auto& v){entered.set_value();struct pollfd p{fd[0],POLLIN,0};check(::poll(&p,1,5000)==1);check(::read(fd[0],v.data(),1)==1);});});
        ready.get();ledger.close();ledger.finish_handler(handler);check(work.request_cancel());check(!work.request_cancel());
        check(pool.available()==0&&!ledger.try_retire());deny([&]{work.settle([](auto&,auto){});});deny([&]{ActorPooledIoV1 w(pool,b,bh);});
        const std::uint8_t x=static_cast<std::uint8_t>(i);check(::write(fd[1],&x,1)==1);worker.get();::close(fd[0]);::close(fd[1]);
        check(pool.available()==0&&!ledger.try_retire());
        std::atomic<unsigned> winners{0},losers{0};
        auto settle=[&]{try{auto e=work.settle([&](auto& v,auto error){check(!error&&v[0]==x&&pool.available()==0&&!ledger.try_retire());++winners;});check(!e);}catch(const std::logic_error&){++losers;}};
        std::thread x1(settle),x2(settle);x1.join();x2.join();check(winners==1&&losers==1&&pool.available()==1&&ledger.try_retire());
    }
    {ActorRetirementLedgerV1 ledger(2,16);auto handler=ledger.begin_handler();ActorPooledIoV1 w(pool,ledger,handler);ledger.close();ledger.finish_handler(handler);
     const auto error=std::make_exception_ptr(std::runtime_error("rejected"));w.fail_submission(error);deny([&]{w.run([](auto&){});});
     auto failure=w.settle([&](auto& v,auto e){check(e==error&&v[0]==0);throw std::runtime_error("callback");});check(failure&&pool.available()==1&&ledger.try_retire());}
    std::cout<<"POOLED_IO_PASS|reuse=65536|pipe_reads=128|settlement_races=128|observed_new=0\n";
}
