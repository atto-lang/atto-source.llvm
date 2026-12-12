// Standalone Linux C++17 replacement-new probe. Counts C++ allocation
// entry points, not direct malloc, OS allocations, startup or teardown.
#include "OwnerCompletionPump.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <new>
#include <algorithm>
#include <thread>
#include <vector>
namespace {
std::atomic<std::size_t> calls{0};
void* allocate(std::size_t n) {
    calls.fetch_add(1,std::memory_order_relaxed);
    if(auto p=std::malloc(n?n:1))return p;
    throw std::bad_alloc();
}
void* aligned_allocate(std::size_t n,std::size_t a) {
    calls.fetch_add(1,std::memory_order_relaxed);
    void* p=nullptr;
    if(posix_memalign(&p,a,n?n:1)==0)return p;
    throw std::bad_alloc();
}
void check(bool ok){if(!ok)std::abort();}
}
void* operator new(std::size_t n){return allocate(n);}
void* operator new[](std::size_t n){return allocate(n);}
void* operator new(std::size_t n,std::align_val_t a){return aligned_allocate(n,static_cast<std::size_t>(a));}
void* operator new[](std::size_t n,std::align_val_t a){return aligned_allocate(n,static_cast<std::size_t>(a));}
void operator delete(void* p) noexcept{std::free(p);}
void operator delete[](void* p) noexcept{std::free(p);}
void operator delete(void* p,std::size_t) noexcept{std::free(p);}
void operator delete[](void* p,std::size_t) noexcept{std::free(p);}
void operator delete(void* p,std::align_val_t) noexcept{std::free(p);}
void operator delete[](void* p,std::align_val_t) noexcept{std::free(p);}
void operator delete(void* p,std::size_t,std::align_val_t) noexcept{std::free(p);}
void operator delete[](void* p,std::size_t,std::align_val_t) noexcept{std::free(p);}
using namespace oreslang::runtime;
using namespace std::chrono_literals;
// Reusable barrier; all storage exists before the measured interval.
class Barrier {
    std::mutex mutex;std::condition_variable cv;
    const std::size_t count;
    std::size_t arrived=0,generation=0;
public:
    explicit Barrier(std::size_t n):count(n){}
    void wait(){
        std::unique_lock<std::mutex> lock(mutex);
        auto g=generation;
        if(++arrived==count){arrived=0;++generation;lock.unlock();cv.notify_all();}
        else cv.wait(lock,[&]{return generation!=g;});
    }
};
using Clock=std::chrono::steady_clock;
constexpr std::size_t WARM=1024, COUNT=10000;
template<std::size_t N> void bench(std::size_t producers){
    using P=OwnerCompletionPump<N>;
    P p;Barrier barrier(producers+1);
    const auto epoch=Clock::now();
    auto ticks=[&]{return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-epoch).count();};
    std::vector<std::atomic<std::int64_t>> stamps(producers*COUNT);
    for(auto& x:stamps)x.store(0,std::memory_order_relaxed);
    std::vector<std::uint64_t> retries(producers,0);
    std::vector<std::size_t> seen(producers,0);
    std::vector<std::int64_t> latency(producers*COUNT);
    std::vector<std::thread> workers;workers.reserve(producers);
    for(std::size_t id=0;id<producers;++id)workers.emplace_back([&,id]{
        for(bool measured:{false,true}){
            const auto count=measured?COUNT:WARM;
            std::uint64_t rejected=0;
            for(std::size_t seq=0;seq<count;++seq){
                auto ticket=p.reserve();
                while(!ticket){++rejected;std::this_thread::yield();ticket=p.reserve();}
                if(measured)stamps[id*COUNT+seq].store(ticks(),std::memory_order_release);
                check(p.complete(*ticket,(std::uint64_t(id)<<32)|seq));
            }
            if(measured)retries[id]=rejected;
            barrier.wait();
            if(!measured)barrier.wait();
        }
        barrier.wait();
    });
    for(std::size_t i=0;i<producers*WARM;++i)
        check(p.run_one(10s,[&](auto v){
            auto id=std::size_t(v>>32),seq=std::size_t(std::uint32_t(v));
            check(id<producers&&seen[id]==seq);++seen[id];
        })==P::Result::ran);
    check(std::all_of(seen.begin(),seen.end(),[](auto x){return x==WARM;}));
    std::fill(seen.begin(),seen.end(),0);
    barrier.wait();
    const auto before=calls.load(std::memory_order_relaxed);
    const auto start=Clock::now();
    barrier.wait();
    for(std::size_t i=0;i<producers*COUNT;++i)
        check(p.run_one(10s,[&](auto v){
            auto id=std::size_t(v>>32),seq=std::size_t(std::uint32_t(v));
            check(id<producers&&seq<COUNT&&seen[id]==seq);++seen[id];
            auto t=stamps[id*COUNT+seq].load(std::memory_order_acquire);
            check(t>0);latency[i]=ticks()-t;check(latency[i]>=0);
        })==P::Result::ran);
    barrier.wait();
    const auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
    const auto delta=calls.load(std::memory_order_relaxed)-before;
    barrier.wait();
    for(auto& worker:workers)worker.join();
    check(std::all_of(seen.begin(),seen.end(),[](auto x){return x==COUNT;}));
    p.seal();check(p.run_one(0ms,[](auto){check(false);})==P::Result::drained);
    check(elapsed>0);
    std::sort(latency.begin(),latency.end());
    auto pctl=[&](std::size_t q){return latency[(latency.size()*q+99)/100-1];};
    std::uint64_t rejected=0;for(auto n:retries)rejected+=n;
    std::cout<<"NATIVE_OWNER_CONTENDED producers="<<producers<<" capacity="<<N<<" completions="<<producers*COUNT
        <<" elapsed_ns="<<elapsed<<" retry_attempts="<<rejected<<" p50_ns="<<pctl(50)<<" p95_ns="<<pctl(95)
        <<" p99_ns="<<pctl(99)<<" new_calls="<<delta<<"\n";
    check(delta==0);
}
int main(){
    const auto start=calls.load(std::memory_order_relaxed);
    void* (*volatile alloc)(std::size_t)=::operator new;
    void* (*volatile align_alloc)(std::size_t,std::align_val_t)=::operator new;
    auto a=alloc(8);auto b=align_alloc(64,std::align_val_t{64});
    check(a&&b&&calls.load(std::memory_order_relaxed)==start+2);
    ::operator delete(a);::operator delete(b,std::align_val_t{64});
    for(std::size_t n:{1,2,4,8,16})bench<8>(n);
    for(std::size_t n:{1,2,4,8,16})bench<64>(n);
    std::cout<<"NATIVE_OWNER_CONTENDED_PASS cases=10 completions=620000 controls=2\n";
}
