// Actual host adapter cycles under additional controlled admission serialization.
// Not historical implementations, guest throughput, or physical CPU affinity.
#define ATTO_WAKE_LANE_LIBRARY_ONLY
#include "wake_lane_bridge.cpp"
#include <chrono>
#include <vector>

constexpr unsigned iterations=20000;
uint64_t measure(unsigned workers,unsigned group,bool saturated){
    WakeLanes q(true);
    struct alignas(64) Gate { std::mutex lock; };
    std::array<Gate,4> gates{};
    std::barrier start(workers+1),finish(workers+1);
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for(unsigned lane=0;lane<workers;++lane)threads.emplace_back([&,lane]{
        const unsigned id=saturated?lane*3:lane;
        start.arrive_and_wait();
        for(unsigned i=0;i<iterations;++i){
            // Equal external lock overhead per mode; only sharing differs.
            std::lock_guard guard(gates[lane/group].lock);
            auto t=q.enqueue(id,lane);assert(t&&q.claim(*t,lane)&&q.arm(*t));
            if(saturated){
                auto a=q.enqueue(id+1,lane),b=q.enqueue(id+2,lane);
                assert(a&&b&&q.wake(*t)&&q.retire_to_wait(*t,lane));
                assert(!q.ready_ticket(id)&&q.cancel(*a));
                assert(q.claim(*b,lane)&&q.complete(*b,lane));
            }else{
                if(i%2)assert(q.wake(*t)&&q.retire_to_wait(*t,lane));
                else assert(q.retire_to_wait(*t,lane)&&q.wake(*t));
            }
            auto next=q.ready_ticket(id);assert(next&&next->gen==t->gen+1);
            assert(q.claim(*next,lane)&&q.complete(*next,lane));
        }
        finish.arrive_and_wait();
    });
    const auto begin=std::chrono::steady_clock::now();
    start.arrive_and_wait();finish.arrive_and_wait();
    const auto end=std::chrono::steady_clock::now();
    for(auto& t:threads)t.join();
    assert(q.invariant());
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end-begin).count());
}
int main(){
    constexpr unsigned groups[]={4,2,1};
    constexpr const char* names[]={"global","domain","lane"};
    for(bool saturated:{false,true})for(unsigned workers:{1u,2u,4u}){
        if(saturated&&workers>2)continue;
        std::array<std::array<uint64_t,5>,3> samples{};
        for(unsigned rep=0;rep<5;++rep)for(unsigned k=0;k<3;++k){
            const unsigned m=(rep+k)%3;
            samples[m][rep]=measure(workers,groups[m],saturated);
        }
        for(unsigned m=0;m<3;++m){
            auto& s=samples[m];std::sort(s.begin(),s.end());
            std::cout<<(saturated?"saturated":"ordinary")<<' '<<workers<<' '<<names[m]
                     <<" median_ns="<<s[2]<<" min_ns="<<s[0]<<" max_ns="<<s[4]<<'\n';
        }
    }
    std::cout<<"WAKE_ADMISSION_BENCH_PASS cases=75 cycles=3000000\n";
}
