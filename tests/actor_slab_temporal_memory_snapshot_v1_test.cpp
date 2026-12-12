// Actual temporal heap regression; host-only, not an Atto guest.
#include "oreslang/runtime/ActorSlabTemporalHeap.hpp"
#include <barrier>
#include <cassert>
#include <cstdio>
#include <thread>
using namespace oreslang::runtime;
using Heap = ActorSlabTemporalHeap;
using Phase = Heap::MemoryPhase;
static ActorSlabHeapConfig config() {
    ActorSlabHeapConfig c;
    c.reserve_bytes=65536; c.budget_bytes=65536; c.commit_granule=4096;
    c.handle_capacity=2; return c;
}
static void check(const Heap::MemorySnapshotV1& s) {
    if(s.phase==Phase::retired || s.phase==Phase::poisoned) {
        assert(!s.pressure); return;
    }
    assert(s.pressure);
    const auto& p=*s.pressure;
    assert(p.live_objects==s.live_slots+s.draining_slots);
    assert(p.live_block_bytes<=p.committed_bytes && p.committed_bytes<=p.budget_bytes);
    if(s.phase==Phase::draining) assert(s.live_slots==0 && s.draining_slots>0);
}
int main() {
    for(unsigned i=0;i<256;++i) {
        Heap h(config(),4096);
        auto a=h.allocate(100), b=h.allocate(4097); assert(a&&b);
        auto before=h.memory_snapshot_v1(); check(before);
        assert(before.phase==Phase::open && before.live_slots==2);
        auto lease=h.acquire(*a,Heap::Mode::read); assert(lease);
        std::barrier gate(2);
        std::thread observer([&]{
            gate.arrive_and_wait();
            for(unsigned j=0;j<256;++j) check(h.memory_snapshot_v1());
        });
        gate.arrive_and_wait();
        assert(h.destroy(*a));
        auto draining=h.memory_snapshot_v1(); check(draining);
        assert(draining.phase==Phase::open && draining.draining_slots==1);
        assert(draining.pressure->live_block_bytes==before.pressure->live_block_bytes);
        h.stop();
        auto stopped=h.memory_snapshot_v1(); check(stopped);
        assert(stopped.phase==Phase::draining && stopped.draining_slots==1);
        assert(stopped.pressure->live_block_bytes>=100);
        lease.reset();
        observer.join();
        auto retired=h.memory_snapshot_v1(); check(retired);
        assert(retired.phase==Phase::retired && !retired.pressure);
        h.stop(); assert(h.memory_snapshot_v1().phase==Phase::retired);
    }
    std::puts("TEMPORAL_MEMORY_SNAPSHOT_PASS races=256 observations=65536");
}
