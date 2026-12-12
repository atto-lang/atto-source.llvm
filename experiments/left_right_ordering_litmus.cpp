// Host-only store-buffering litmus for the Left-Right control variables.
// Both zero is forbidden for sequential consistency, not for release/acquire.
#include <atomic>
#include <barrier>
#include <cstdint>
#include <iostream>
#include <thread>
struct alignas(64) Cell { std::atomic<unsigned> value{0}; };
struct alignas(64) Result { unsigned value=0; };
std::uint64_t run(bool sc, unsigned rounds) {
    Cell announced, published;
    Result reader, writer;
    std::barrier phase(3);
    auto store_order=sc?std::memory_order_seq_cst:std::memory_order_release;
    auto load_order=sc?std::memory_order_seq_cst:std::memory_order_acquire;
    std::thread r([&]{for(unsigned i=0;i<rounds;++i){phase.arrive_and_wait(); announced.value.store(1,store_order); reader.value=published.value.load(load_order); phase.arrive_and_wait();}});
    std::thread w([&]{for(unsigned i=0;i<rounds;++i){phase.arrive_and_wait(); published.value.store(1,store_order); writer.value=announced.value.load(load_order); phase.arrive_and_wait();}});
    std::uint64_t both_zero=0;
    for(unsigned i=0;i<rounds;++i){announced.value.store(0,std::memory_order_relaxed); published.value.store(0,std::memory_order_relaxed); phase.arrive_and_wait(); phase.arrive_and_wait(); if(reader.value==0 && writer.value==0) ++both_zero;}
    r.join(); w.join(); return both_zero;
}
int main(){constexpr unsigned rounds=100000; auto ra=run(false,rounds); auto sc=run(true,rounds); std::cout<<"rounds_per_mode="<<rounds<<" release_acquire_both_zero="<<ra<<" seq_cst_both_zero="<<sc<<'\n'; return sc!=0;}
