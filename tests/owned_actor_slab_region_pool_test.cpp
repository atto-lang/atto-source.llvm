// HOST_ONLY: actual slab heap and region pool, single scheduler thread.
#include "oreslang/runtime/OwnedActorSlabRegionPool.hpp"
#include <cstdio>
#include <cstdlib>
#include <type_traits>
using namespace oreslang::runtime;
#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x); std::abort(); } } while (false)

int main() {
#if defined(ORES_SLAB_HEAP_HAS_MMAP)
    using P = OwnedActorSlabRegionPoolSmall;
    static_assert(!std::is_copy_constructible_v<P::Pin>);
    static_assert(!std::is_copy_constructible_v<P::Session>);
    P pool(1, 16*1024, 2);
    REQUIRE(pool.ok() && pool.available() == 1);
    REQUIRE(!pool.open(0));
    // Deterministically impossible capacities must never acquire/quarantine
    // a slot. The exact boundary fits the table, even without payload space.
    for (unsigned round=0; round<4096; ++round) {
        for (std::uint32_t cap : {0u,2041u,2048u,1073741824u,UINT32_MAX}) {
            REQUIRE(!pool.open(cap));
            REQUIRE(pool.available()==1);
        }
    }
    {
        auto edge=pool.open(2040);
        REQUIRE(edge && pool.available()==0);
        edge.close();
        REQUIRE(edge.retired() && edge.recycled() && pool.available()==1);
    }
    std::puts("OWNED_SLAB_PREFLIGHT_PASS invalid_requests=20480 capacity_boundary=2040");
    for (unsigned cycle=0; cycle<4096; ++cycle) {
        auto session=pool.open(8);
        REQUIRE(session && pool.available()==0);
        auto p=session.pin(), q=session.pin();
        REQUIRE(p && q && !session.pin());
        auto h=p.allocate(16);
        REQUIRE(h && p.write(h.value,0,0x5a)==SlabStatus::Ok);
        REQUIRE(q.read(h.value,0) && q.read(h.value,0).value==0x5a);
        REQUIRE(p.read(h.value,16).status==SlabStatus::InvalidSize);
        REQUIRE(p.read(h.value,std::numeric_limits<std::size_t>::max()).status==SlabStatus::InvalidSize);
        session.close(); session.close();
        REQUIRE(!session && !session.pin() && !session.retired() && !session.recycled());
        REQUIRE(!pool.open(8));
        REQUIRE(p.allocate(16).status==SlabStatus::Retired);
        REQUIRE(p.free(h.value)==SlabStatus::Retired);
        REQUIRE(q.write(h.value,0,0x6b)==SlabStatus::Ok);
        P::Pin moved=std::move(p);
        REQUIRE(!p && moved);
        p.reset(); moved.reset(); moved.reset();
        REQUIRE(!session.retired() && pool.available()==0);
        REQUIRE(q.read(h.value,0).value==0x6b);
        q.reset();
        REQUIRE(session.retired() && session.recycled() && pool.available()==1);
        auto next=pool.open(8);
        auto np=next.pin();
        auto fresh=np.allocate(16);
        REQUIRE(next && np && fresh);
        REQUIRE(np.read(h.value,0).status==SlabStatus::InvalidRef);
        REQUIRE(np.read(fresh.value,0) && np.read(fresh.value,0).value==0);
        REQUIRE(np.free(fresh.value)==SlabStatus::Ok);
        REQUIRE(!np.read(fresh.value,0));
        next.close(); np.reset();
        REQUIRE(next.retired() && next.recycled() && pool.available()==1);
    }
    // Rounded small and large block padding must not become visible to a pin.
    {
        P ppool(1,16*1024,2);
        auto session=ppool.open(8);
        auto p=session.pin(),q=session.pin();
        REQUIRE(session && p && q);
        for (const std::size_t bytes : {std::size_t{1},std::size_t{17},std::size_t{1001}}) {
            auto h=p.allocate(bytes);
            REQUIRE(h);
            REQUIRE(p.write(h.value,bytes-1,0x71)==SlabStatus::Ok);
            REQUIRE(q.read(h.value,bytes-1).value==0x71);
            REQUIRE(p.write(h.value,bytes,0x72)==SlabStatus::InvalidSize);
            REQUIRE(q.read(h.value,bytes).status==SlabStatus::InvalidSize);
            REQUIRE(q.read(h.value,std::numeric_limits<std::size_t>::max()).status==SlabStatus::InvalidSize);
            const auto copy=h.value;
            REQUIRE(p.free(h.value)==SlabStatus::Ok);
            REQUIRE(!q.read(copy,0));
        }
        auto fresh=p.allocate(17);
        REQUIRE(fresh);
        session.close();
        REQUIRE(q.write(fresh.value,16,0x73)==SlabStatus::Ok);
        REQUIRE(q.write(fresh.value,17,0x74)==SlabStatus::InvalidSize);
        p.reset();q.reset();
        REQUIRE(session.retired() && session.recycled());
    }
    // Session destruction requests close; a surviving pin keeps the heap and
    // pool alive. Even destruction of the public pool wrapper cannot unmap it.
    P::Pin survivor;
    P::ScopedHandle h;
    {
        P ephemeral(1,16*1024,1);
        {
            auto s=ephemeral.open(8);
            survivor=s.pin();
            auto v=survivor.allocate(16);
            REQUIRE(v); h=v.value;
            REQUIRE(survivor.write(h,0,0x33)==SlabStatus::Ok);
        }
        REQUIRE(ephemeral.available()==0 && !ephemeral.open(8));
        REQUIRE(survivor.allocate(16).status==SlabStatus::Retired);
    }
    REQUIRE(survivor.read(h,0) && survivor.read(h,0).value==0x33);
    survivor.reset(); REQUIRE(!survivor);
    // Separate pool and separate actor identities reject foreign handles.
    P a(1,16*1024,1),b(1,16*1024,1);
    auto sa=a.open(8),sb=b.open(8);
    auto pa=sa.pin(),pb=sb.pin();
    auto ha=pa.allocate(16),hb=pb.allocate(16);
    REQUIRE(ha&&hb&&pb.read(ha.value,0).status==SlabStatus::InvalidRef);
    REQUIRE(pa.read(hb.value,0).status==SlabStatus::InvalidRef);
    std::puts("OWNED_SLAB_RETIREMENT_PASS cycles=4096");
    return 0;
#else
    std::fputs("NOT_EXECUTED: mmap unavailable\n",stderr);
    return 77;
#endif
}
