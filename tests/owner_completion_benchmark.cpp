// Standalone benchmark, no timing threshold. End-to-end same-owner round trip.
// Clock reads are included in sampled latency, but excluded from the throughput loop.
// Construction, sample storage and output are outside measured intervals.
#include "OwnerCompletionPump.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <iostream>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
static void check(bool ok){if(!ok)std::abort();}
template<std::size_t N> void bench(){
    using P=OwnerCompletionPump<N>;P p;
    std::uint64_t observed=0;
    auto cycle=[&](std::uint64_t value){
        auto t=p.reserve();check(t.has_value());check(p.complete(*t,value));
        check(p.run_one(0ms,[&](auto v){observed=v;})==P::Result::ran);
        check(observed==value);
    };
    constexpr std::size_t rounds=200000,samples=20000;
    for(std::size_t i=0;i<32768;++i)cycle(i);
    const auto start=Clock::now();
    for(std::size_t i=0;i<rounds;++i)cycle(i);
    const auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
    std::array<std::int64_t,samples> times{};
    for(std::size_t i=0;i<samples;++i){
        const auto t=Clock::now();cycle(i);
        times[i]=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-t).count();
    }
    std::sort(times.begin(),times.end());
    const auto percentile=[&](std::size_t pctl){return times[(samples*pctl+99)/100-1];};
    check(elapsed>0&&times.front()>=0);
    p.seal();check(p.run_one(0ms,[](auto){check(false);})==P::Result::drained);
    std::cout<<"NATIVE_OWNER_BENCH capacity="<<N<<" rounds="<<rounds<<" elapsed_ns="<<elapsed
             <<" samples="<<samples<<" p50_ns="<<percentile(50)<<" p95_ns="<<percentile(95)
             <<" p99_ns="<<percentile(99)<<" max_ns="<<times.back()<<"\n";
}
int main(){bench<1>();bench<8>();bench<64>();std::cout<<"NATIVE_OWNER_BENCH_PASS capacities=3 rounds=600000 samples=60000\n";}
