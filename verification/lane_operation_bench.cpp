// Host queue operations, not guest actor throughput or cache-counter evidence.
#define ATTO_LANE_QUEUE_LIBRARY_ONLY
#include "lane_lock.cpp"
#include <algorithm>
#include <chrono>
#include <vector>

constexpr unsigned iterations=50000;
uint64_t measure(unsigned workers,bool migrate) {
    Queues q;
    std::barrier start(workers+1),finish(workers+1);
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for(unsigned w=0;w<workers;++w) threads.emplace_back([&,w]{
        const unsigned lane=migrate?w*2:w;
        start.arrive_and_wait();
        for(unsigned i=0;i<iterations;++i) {
            const auto gen=q.enqueue(w,lane);
            assert(gen==i+1);
            const Queues::Ticket t{w,gen};
            if(migrate) {
                assert(q.transfer(t,lane,lane+1));
                assert(q.transfer(t,lane+1,lane));
                assert(!q.transfer(t,lane,lane+1));
            }
            assert(q.claim(t,lane));
            assert(q.finish(t,lane));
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
int main() {
    std::cout<<"alignment="<<ATTO_HOST_LANE_ALIGNMENT<<" queue_bytes="<<sizeof(Queues)<<'\n';
    for(bool migrate:{false,true}) for(unsigned workers:{1u,2u,4u}) {
        if(migrate&&workers>2)continue;
        std::array<uint64_t,5> samples{};
        for(auto& n:samples)n=measure(workers,migrate);
        std::sort(samples.begin(),samples.end());
        std::cout<<(migrate?"roundtrip":"local")<<' '<<workers<<" median_ns="<<samples[2]<<" min_ns="<<samples[0]<<" max_ns="<<samples[4]<<'\n';
    }
    std::cout<<"LANE_OPERATIONS_PASS cases=25\n";
}
