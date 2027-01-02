#include "oreslang/runtime/OwnedActorSlabRegionPool.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
using namespace oreslang::runtime;
#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x); std::abort(); } } while (false)
template<class Pool> void run() {
    Pool pool(1, 128*1024, 2);
    REQUIRE(pool.ok());
    constexpr std::size_t sizes[]={1,17,1001,4097,65537};
    for (unsigned cycle=0;cycle<128;++cycle) {
        auto s=pool.open(16);
        REQUIRE(s && !pool.open(16));
        auto p=s.pin(),q=s.pin();
        REQUIRE(p&&q);
        for (auto size:sizes) {
            auto h=p.allocate(size);
            REQUIRE(h);
            std::array<std::uint8_t,65538> src{},dst{};
            for(std::size_t i=0;i<size;++i)src[i]=static_cast<std::uint8_t>(i*37+cycle+1);
            REQUIRE(p.write_bytes(h.value,0,src.data(),size)==SlabStatus::Ok);
            REQUIRE(q.read_bytes(h.value,0,dst.data(),size)==SlabStatus::Ok);
            REQUIRE(src==dst);
            REQUIRE(p.write_bytes(h.value,size,nullptr,0)==SlabStatus::Ok);
            REQUIRE(q.read_bytes(h.value,size,nullptr,0)==SlabStatus::Ok);
            REQUIRE(p.write_bytes(h.value,size,src.data(),1)==SlabStatus::InvalidSize);
            REQUIRE(p.write_bytes(h.value,size-1,src.data(),2)==SlabStatus::InvalidSize);
            REQUIRE(p.write_bytes(h.value,0,nullptr,1)==SlabStatus::InvalidRef);
            REQUIRE(p.write_bytes(h.value,1,src.data(),std::numeric_limits<std::size_t>::max())==SlabStatus::InvalidSize);
            REQUIRE(q.read_bytes(h.value,0,nullptr,1)==SlabStatus::InvalidRef);
            dst.fill(0x7b);
            const auto before=dst;
            REQUIRE(q.read_bytes(h.value,size,dst.data(),1)==SlabStatus::InvalidSize);
            REQUIRE(dst==before);
            REQUIRE(q.read_bytes(h.value,0,dst.data(),size)==SlabStatus::Ok);
            REQUIRE(std::equal(src.begin(),src.begin()+size,dst.begin()));
            REQUIRE(p.free(h.value)==SlabStatus::Ok);
            REQUIRE(q.read_bytes(h.value,0,nullptr,0)!=SlabStatus::Ok);
        }
        auto h=p.allocate(17);
        REQUIRE(h);
        std::array<std::uint8_t,17> src{},dst{};
        src.fill(0xac);
        s.close();
        REQUIRE(!s.pin()&&!s.retired());
        REQUIRE(p.write_bytes(h.value,0,src.data(),src.size())==SlabStatus::Ok);
        p.reset();
        REQUIRE(pool.available()==0);
        REQUIRE(q.read_bytes(h.value,0,dst.data(),dst.size())==SlabStatus::Ok);
        REQUIRE(src==dst);
        q.reset();
        REQUIRE(s.retired()&&s.recycled()&&pool.available()==1);
        auto next=pool.open(16);
        auto n=next.pin();
        REQUIRE(n.read_bytes(h.value,0,nullptr,0)==SlabStatus::InvalidRef);
        auto fresh=n.allocate(17);
        REQUIRE(fresh);
        REQUIRE(n.read_bytes(fresh.value,0,dst.data(),dst.size())==SlabStatus::Ok);
        for(auto v:dst)REQUIRE(v==0);
    }
}
int main(){
#if ORES_SLAB_HEAP_HAS_MMAP
    run<BasicOwnedSlabRegionPool<1024>>();
    run<BasicOwnedSlabRegionPool<2048>>();
    run<BasicOwnedSlabRegionPool<4096>>();
    std::puts("OWNED_BULK_PASS profiles=3 cycles=384");
    return 0;
#else
    return 77;
#endif
}
