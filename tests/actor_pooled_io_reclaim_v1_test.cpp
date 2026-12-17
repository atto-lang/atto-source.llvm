#include "ActorPooledIoV1.hpp"
#include <cstdlib>
#include <iostream>
#include <new>
#include <thread>
#include <future>
using namespace atto::host;
constexpr std::size_t extent=123457;
static std::atomic<void*> watched{nullptr};
static std::atomic<unsigned> releases{0};
void* operator new(std::size_t n){
    if(auto* p=std::malloc(n?n:1)){
        if(n==extent*2){void* empty=nullptr;if(!watched.compare_exchange_strong(empty,p))std::abort();}
        return p;
    }
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
    if(p){void* expected=p;if(watched.compare_exchange_strong(expected,nullptr))++releases;}
    std::free(p);
}
void operator delete(void* p,std::size_t) noexcept {::operator delete(p);}
void check(bool b){if(!b)throw std::logic_error("pool reclaim invariant");}
int main(){
    for(unsigned i=0;i<128;++i){
        const auto before=releases.load();ActorIoBufferPoolV1 p(2,extent);
        check(watched.load()!=nullptr&&p.snapshot().storage_bytes==extent*2&&!p.release_storage());
        ActorRetirementLedgerV1 a(2,extent),b(2,extent);auto ah=a.begin_handler(),bh=b.begin_handler();
        ActorPooledIoV1 x(p,a,ah),y(p,b,bh);p.close();a.close();b.close();a.finish_handler(ah);b.finish_handler(bh);
        check(!p.release_storage()&&releases==before);x.run([](auto& v){v[0]=7;});y.run([](auto& v){v[0]=9;});
        check(!p.release_storage());check(!x.settle([&](auto& v,auto e){check(!e&&v[0]==7&&!p.release_storage());}));
        check(a.try_retire()&&!b.try_retire()&&!p.release_storage());
        std::promise<void> entered,leave;auto gate=leave.get_future();
        auto settle=std::async(std::launch::async,[&]{return y.settle([&](auto& v,auto e){check(!e&&v[0]==9);entered.set_value();gate.wait();check(v[0]==9);});});
        entered.get_future().wait();check(!p.release_storage()&&watched.load()!=nullptr&&releases==before);leave.set_value();check(!settle.get());
        check(p.drain_status().drained()&&b.try_retire());std::atomic<bool> go{false};
        auto dispose=[&]{while(!go.load())std::this_thread::yield();check(p.release_storage());check(releases==before+1&&watched.load()==nullptr);};
        std::thread t1(dispose),t2(dispose);go=true;t1.join();t2.join();
        auto s=p.snapshot();check(s.closed&&s.drained()&&s.capacity==2&&s.available==2&&s.storage_bytes==0);
        check(p.release_storage()&&releases==before+1);
    }
    // Pool storage can be reclaimed even if an abandoned, never-run operation
    // leaves independent ledger debt. The pool receipt is not actor retirement.
    {ActorIoBufferPoolV1 p(2,extent);ActorRetirementLedgerV1 l(2,extent);auto h=l.begin_handler();
     {ActorPooledIoV1 abandoned(p,l,h);}p.close();l.close();l.finish_handler(h);
     check(p.release_storage()&&p.snapshot().storage_bytes==0&&!l.try_retire()&&l.io_budget().used==extent);}
    check(releases==129&&watched.load()==nullptr);
    std::cout<<"POOL_RECLAIM_PASS|shared_pool=128|competing_dispose=128|payload_releases=129|independent_debt=1\n";
}
