#include "oreslang/runtime/ActorSlabHeap.hpp"
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <cstring>
using namespace oreslang::runtime;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"PEAK_FAIL line=%d: %s\n",__LINE__,#x); std::abort(); } } while(0)
template<class Heap> void profile(std::size_t page) {
    constexpr auto slab=Heap::kPageBytes;
    ActorSlabHeapConfig c{};
    c.reserve_bytes=page*4;
    c.budget_bytes=page+1;
    c.commit_granule=slab;
    Heap h(c);
    CHECK(h.ok());
    auto root=h.allocate(slab-64);
    CHECK(root);
    auto p=h.resolve(root.value,slab-64);
    CHECK(p);
    std::memset(p.value,0x6b,slab-64);
    CHECK(h.stats().committed_bytes==page);
    for(std::size_t i=1;i<page/slab;i++) CHECK(h.allocate(slab-64));
    const auto before=h.stats();
    CHECK(h.allocate(slab-64).status==SlabStatus::BudgetExceeded);
    CHECK(h.stats().committed_bytes==page && h.stats().live_objects==before.live_objects);
    auto retained=h.resolve(root.value,slab-64);CHECK(retained);
    for(std::size_t i=0;i<slab-64;i++) CHECK(static_cast<unsigned char*>(retained.value)[i]==0x6b);
    h.retire(); CHECK(h.stats().committed_bytes==0);
    c.budget_bytes=page*2;
    Heap grown(c); CHECK(grown.ok());
    for(std::size_t i=0;i<2*page/slab;i++) CHECK(grown.allocate(slab-64));
    CHECK(grown.stats().committed_bytes==2*page);
    CHECK(grown.allocate(slab-64).status==SlabStatus::BudgetExceeded);
    c.budget_bytes=page-1;
    Heap too_small(c); CHECK(!too_small.ok());
}
int main(){
#if ORES_SLAB_HEAP_HAS_MMAP
    const long p=::sysconf(_SC_PAGESIZE);
    CHECK(p>=4096 && p%4096==0);
    auto page=static_cast<std::size_t>(p);
    profile<BasicActorSlabHeap<1024>>(page);
    profile<BasicActorSlabHeap<2048>>(page);
    profile<BasicActorSlabHeap<4096>>(page);
    BasicActorHeapRegionPool<1024> invalid(1,std::numeric_limits<std::size_t>::max());
    CHECK(!invalid.ok());
    std::printf("NATIVE_OS_PAGE_COMMIT_PASS profiles=3 page=%zu\n",page);
#else
    return 77;
#endif
}
