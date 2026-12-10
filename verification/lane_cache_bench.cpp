// Host microbenchmark, not a production scheduler or CPU-affinity test.
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

struct Packed { std::atomic<uint64_t> count{0}; };
struct alignas(64) Isolated { std::atomic<uint64_t> count{0}; };
static_assert(alignof(Isolated)==64 && sizeof(Isolated)%64==0);
struct Locked { std::mutex lock; uint64_t count=0; };
struct alignas(64) IsolatedLocked { std::mutex lock; uint64_t count=0; };
static_assert(alignof(IsolatedLocked)==64 && sizeof(IsolatedLocked)%64==0);
constexpr unsigned iterations=200000;

template<class Lane, class Step, class Read>
uint64_t run(unsigned workers, Step step, Read read) {
    alignas(64) std::array<Lane,4> lanes{};
    std::mutex global;
    std::barrier start(workers+1), finish(workers+1);
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for(unsigned i=0;i<workers;++i) threads.emplace_back([&,i]{
        start.arrive_and_wait();
        for(unsigned j=0;j<iterations;++j) step(lanes[i],global);
        finish.arrive_and_wait();
    });
    auto begin=std::chrono::steady_clock::now();
    start.arrive_and_wait(); finish.arrive_and_wait();
    auto end=std::chrono::steady_clock::now();
    for(auto& t:threads) t.join();
    for(unsigned i=0;i<4;++i) assert(read(lanes[i])==(i<workers?iterations:0));
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end-begin).count());
}
int main() {
    std::cout<<"packed_atomic="<<sizeof(Packed)<<" isolated_atomic="<<sizeof(Isolated)
             <<" packed_lock="<<sizeof(Locked)<<" isolated_lock="<<sizeof(IsolatedLocked)<<'\n';
    const auto increment=[](auto& lane,auto&){lane.count.fetch_add(1,std::memory_order_relaxed);};
    const auto atomic_read=[](auto& lane){return lane.count.load(std::memory_order_relaxed);};
    const auto local=[](auto& lane,auto&){std::lock_guard guard(lane.lock); ++lane.count;};
    const auto global=[](auto& lane,auto& lock){std::lock_guard guard(lock); ++lane.count;};
    const auto read=[](auto& lane){return lane.count;};
    for(unsigned n:{1u,2u,4u}) {
        std::array<std::array<uint64_t,5>,5> samples{};
        for(unsigned rep=0;rep<5;++rep) for(unsigned k=0;k<5;++k) {
            unsigned mode=(k+rep)%5;
            switch(mode) {
            case 0: samples[mode][rep]=run<Packed>(n,increment,atomic_read); break;
            case 1: samples[mode][rep]=run<Isolated>(n,increment,atomic_read); break;
            case 2: samples[mode][rep]=run<Locked>(n,local,read); break;
            case 3: samples[mode][rep]=run<IsolatedLocked>(n,local,read); break;
            case 4: samples[mode][rep]=run<IsolatedLocked>(n,global,read); break;
            }
        }
        constexpr const char* names[]={"packed_atomic","isolated_atomic","packed_lane_lock","isolated_lane_lock","global_lock"};
        for(unsigned mode=0;mode<5;++mode) {
            auto& s=samples[mode]; std::sort(s.begin(),s.end());
            std::cout<<n<<' '<<names[mode]<<" median_ns="<<s[2]<<" min_ns="<<s[0]<<" max_ns="<<s[4]<<'\n';
        }
    }
    std::cout<<"LANE_CACHE_BENCH_PASS cases=75\n";
}
