#include "oreslang/runtime/ActorSlabHeap.hpp"
#include <array>
#include <cassert>
#include <cstdio>
using namespace oreslang::runtime;

int main() {
    constexpr std::array<std::uint64_t, 8> v{0,1,2,4096,8192,9007199254740993ULL,9223372036854775807ULL,18446744073709551615ULL};
    unsigned checks=0, accepted=0;
    for(bool retired:{false,true}) for(auto l:v) for(auto c:v) for(auto b:v) for(auto r:v) for(auto o:v) {
        auto x=checked_slab_memory_pressure_v1(retired,l,c,b,r,o);
        bool valid=!retired && r<=9223372036854775807ULL && b<=r && c<=b && l<=c && o<=l && ((l==0)==(o==0));
        assert(x.has_value()==valid);
        if(x){assert(x->live_block_bytes==l && x->committed_bytes==c && x->budget_bytes==b && x->reserved_bytes==r && x->live_objects==o); ++accepted;}
        ++checks;
    }
    assert(checks==65536 && accepted==336);
    ActorSlabHeapConfig cfg;
    cfg.reserve_bytes=1u<<20;
    cfg.budget_bytes=1u<<18;
    cfg.commit_granule=4096;
    ActorSlabHeap heap(cfg);
    assert(heap.ok());
    auto empty=heap.slab_memory_pressure_v1();
    assert(empty && empty->live_block_bytes==0 && empty->live_objects==0);
    auto a=heap.allocate(100,8), b=heap.allocate(4097,8);
    assert(a && b);
    auto full=heap.slab_memory_pressure_v1();
    assert(full && full->live_objects==2 && full->live_block_bytes>=4197);
    assert(full->live_block_bytes<full->committed_bytes);
    assert(full->committed_bytes<=full->budget_bytes && full->budget_bytes<=full->reserved_bytes);
    assert(!heap.allocate(1u<<20,8));
    auto denied=heap.slab_memory_pressure_v1();
    assert(denied && denied->live_block_bytes==full->live_block_bytes && denied->committed_bytes==full->committed_bytes && denied->live_objects==2);
    assert(heap.free(a.value)==SlabStatus::Ok);
    assert(heap.slab_memory_pressure_v1()->live_objects==1);
    assert(heap.free(b.value)==SlabStatus::Ok);
    auto after=heap.slab_memory_pressure_v1();
    assert(after && after->live_block_bytes==0 && after->live_objects==0);
    assert(after->committed_bytes==full->committed_bytes);
    for (int i=0;i<1024;++i) {
        auto r=heap.allocate(100,8);
        assert(r && heap.free(r.value)==SlabStatus::Ok);
        auto p=heap.slab_memory_pressure_v1();
        assert(p && p->live_block_bytes==0 && p->live_objects==0 && p->committed_bytes==after->committed_bytes);
    }
    heap.retire();
    assert(!heap.slab_memory_pressure_v1());
    heap.retire();
    assert(!heap.slab_memory_pressure_v1());
    std::printf("SLAB_PRESSURE_PASS %u %u %u 1024\n",checks,accepted,checks-accepted);
}
