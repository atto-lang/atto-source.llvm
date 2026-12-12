// Allocator-level parity with Java #2750 and Rust #1077.
#include "oreslang/runtime/ActorSlabHeap.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace oreslang::runtime;
using Ref=ActorSlabHeap::Ref;
static_assert(sizeof(Ref)==4);
static_assert(sizeof(ActorSlabHeap::Handle32)==4);
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"failed at %d: %s\n",__LINE__,#x); std::exit(1); } } while(0)
static ActorSlabHeapConfig config(unsigned handles=0) {
    ActorSlabHeapConfig c;
    c.reserve_bytes=65536; c.budget_bytes=65536; c.commit_granule=4096;
    c.handle_capacity=handles; c.handle_generation_bits=handles?3:0;
    return c;
}
int main() {
    ActorSlabHeap a(config()),b(config());
    CHECK(a.ok() && b.ok());
    auto x=a.allocate(16,8),y=b.allocate(16,8);
    CHECK(x && y); CHECK(x.value.storage()==y.value.storage());
    auto px=a.resolve(x.value,8),py=b.resolve(y.value,8);
    CHECK(px && py);
    const unsigned char first[8]={17,0,0,0,0,0,0,0}, second[8]={29,0,0,0,0,0,0,0};
    std::memcpy(px.value,first,8); std::memcpy(py.value,second,8);
    CHECK(std::memcmp(a.resolve(x.value,8).value,first,8)==0);
    CHECK(std::memcmp(b.resolve(y.value,8).value,second,8)==0);
    ActorSlabHeap h(config(1)); CHECK(h.ok());
    auto anchor=h.allocate(16,8),old=h.allocate(16,8);
    CHECK(anchor && old); CHECK(h.free(old.value)==SlabStatus::Ok);
    auto reused=h.allocate(16,8); CHECK(reused && reused.value.storage()==old.value.storage());
    CHECK(h.free(reused.value)==SlabStatus::Ok);
    auto first_h=h.allocate_handle(16,8); CHECK(first_h);
    CHECK(h.free_handle(first_h.value)==SlabStatus::Ok);
    auto next=h.allocate_handle(16,8); CHECK(next && !(next.value==first_h.value));
    CHECK(h.resolve_handle(first_h.value).status==SlabStatus::StaleHandle);
    CHECK(h.resolve_handle(next.value));
    CHECK(h.free_handle(next.value)==SlabStatus::Ok);
    CHECK(h.free(anchor.value)==SlabStatus::Ok);
    CHECK(h.stats().live_objects==0);
    std::puts("SLAB_STORAGE_PLACEMENT_PARITY_PASS cases=2");
}
