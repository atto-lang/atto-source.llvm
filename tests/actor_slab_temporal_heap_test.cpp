// Actual ActorSlabHeap-backed host regression, not compiled Atto guest evidence.
#include "oreslang/runtime/ActorSlabTemporalHeap.hpp"
#include <array>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <thread>
using namespace oreslang::runtime;
using Heap = ActorSlabTemporalHeap;
using Mode = Heap::Mode;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x); std::abort(); } } while(0)
static ActorSlabHeapConfig config(unsigned n = 2, unsigned bits = 3) {
    ActorSlabHeapConfig c;
    c.reserve_bytes = 65536; c.budget_bytes = 65536; c.commit_granule = 4096;
    c.handle_capacity = n; c.handle_generation_bits = bits; return c;
}
static constexpr std::array<std::byte, 1> payload{std::byte{42}};
int main() {

static void nested_matrix(){
    unsigned cases=0, denied=0, unwound=0;
    for(bool same:{false,true})for(Mode outer:{Mode::read,Mode::write})
    for(Mode inner:{Mode::read,Mode::write})for(int action:{0,1,2})
    for(bool unwind:{false,true}){
        Heap h(config(),4096);auto a=h.allocate(4),b=h.allocate(4);CHECK(a&&b);
        const auto& target=same?*a:*b;
        const bool admit=!same||(outer==Mode::read&&inner==Mode::read);
        const std::array<std::byte,1> v19{std::byte{19}},v23{std::byte{23}},zero{std::byte{0}};
        bool caught=false;
        try{
            auto x=h.acquire(*a,outer);CHECK(x);
            if(outer==Mode::write)CHECK(x->write(0,v19));
            auto y=h.acquire(target,inner);
            CHECK(bool(y)==admit);
            if(!admit){++denied;CHECK(h.stats().slab_live==2&&h.stats().open);}
            else{
                if(inner==Mode::write)CHECK(y->write(0,v23));
                if(action==1)CHECK(h.destroy(target));
                if(action==2)h.stop();
                CHECK(h.stats().slab_live==std::size_t(same&&action==2?1:2)&&h.stats().open==(action!=2));
                std::array<std::byte,1> out{};
                CHECK(x->read(0,out)&&out==(outer==Mode::write?v19:zero));
                CHECK(y->read(0,out)&&out==(inner==Mode::write?v23:zero));
                if(unwind)throw 123;
            }
        }catch(int n){CHECK(n==123);caught=true;++unwound;}
        CHECK(caught==(admit&&unwind));
        CHECK(h.stats().slab_live==std::size_t(admit&&action==2?0:admit&&action==1?1:2));
        CHECK(h.stats().open==!(admit&&action==2)&&!h.stats().poisoned);
        if(admit&&action!=0)CHECK(!h.acquire(target,Mode::read));
        if(!(admit&&(action==2||(action==1&&same)))){
            auto r=h.acquire(*a,Mode::read);std::array<std::byte,1> out{};
            CHECK(r&&r->read(0,out)&&out==(outer==Mode::write?v19:zero));
        }
        h.stop();CHECK(!h.stats().open&&h.stats().slab_live==0&&!h.stats().poisoned);++cases;
    }
    CHECK(cases==48&&denied==18&&unwound==15);
    std::puts("TEMPORAL_CPP_MATRIX_PASS cases=48 denied=18 unwind=15");
}

static void promotion_matrix(){
    unsigned cases=0;
    for(unsigned v=0;v<64;++v){
        Heap h(config(),4096);
        std::array<std::byte,16> value{};value.fill(static_cast<std::byte>(v));
        std::optional<std::array<std::byte,16>> input{value};
        auto a=h.promote_bytes(input);CHECK(a&&!input&&!h.promote_bytes(input));
        auto peer=h.allocate(16);CHECK(peer);
        std::optional<std::array<std::byte,16>> denied{value};
        CHECK(!h.promote_bytes(denied)&&denied&&*denied==value&&h.stats().slab_live==2);
        auto r=h.acquire(*a,Mode::read);CHECK(r);
        std::array<std::byte,16> out{};CHECK(r->read(0,out)&&out==value);
        CHECK(h.destroy(*peer));auto b=h.promote_bytes(denied);CHECK(b&&!denied);
        h.stop();CHECK(h.stats().slab_live==1&&!h.acquire(*b,Mode::read));
        CHECK(r->read(0,out)&&out==value);
        std::optional<std::array<std::byte,16>> closed{value};
        CHECK(!h.promote_bytes(closed)&&closed&&*closed==value);
        r.reset();CHECK(h.stats().slab_live==0&&!h.stats().poisoned);++cases;
    }
    Heap h(config(),4096);
    std::optional<std::array<std::byte,65536>> big{std::array<std::byte,65536>{}};
    big->fill(std::byte{91});
    CHECK(!h.promote_bytes(big)&&big&&h.stats().slab_live==0);
    for(auto b:*big)CHECK(b==std::byte{91});
    std::optional<std::array<std::byte,0>> empty{std::array<std::byte,0>{}};
    CHECK(!h.promote_bytes(empty)&&empty&&h.stats().slab_live==0);
    CHECK(cases==64);
    std::puts("CPP_PROMOTE_BYTES_PASS success_retry=64 full_denials=64 closed_denials=64 size_budget_denial=1 empty_denial=1");
}
int main() {
    promotion_matrix();
    nested_matrix();
    static_assert(sizeof(ActorSlabHeap::Handle32) == 4);
    bool denied = false;
    try { Heap too_small(config(), 0); } catch (const std::invalid_argument&) { denied = true; }
    CHECK(denied);
    // The wrapper must retain the allocator-issued scoped handle, not synthesize
    // release authority from the packed word. Exercise cross-issuer raw API too.
    { ActorSlabHeap first(config(1)), second(config(1));
      auto x=first.allocate_scoped_handle(1), y=second.allocate_scoped_handle(1);
      CHECK(x && y && x.value.word()==y.value.word());
      CHECK(!second.resolve_scoped_handle(x.value));
      CHECK(second.free_scoped_handle(x.value)==SlabStatus::InvalidRef);
      CHECK(first.free_scoped_handle(x.value)==SlabStatus::Ok);
      CHECK(second.free_scoped_handle(y.value)==SlabStatus::Ok);
    }
    Heap a(config(1), 4096), b(config(1), 4096);
    auto h = a.allocate(1), other = b.allocate(1);
    CHECK(h && other && !a.acquire(*other, Mode::read) && !b.acquire(*h, Mode::read));
    auto w = a.acquire(*h, Mode::write);
    CHECK(w && w->write(0, payload) && !w->write(1, payload));
    CHECK(!a.acquire(*h, Mode::read) && !a.acquire(*h, Mode::write));
    w.reset();
    auto r1 = a.acquire(*h, Mode::read), r2 = a.acquire(*h, Mode::read);
    CHECK(r1 && r2 && !r1->write(0,payload) && !a.acquire(*h, Mode::write));
    CHECK(a.destroy(*h) && !a.destroy(*h) && !a.acquire(*h, Mode::read));
    CHECK(a.stats().draining == 1 && a.stats().slab_live == 1 && !a.allocate(1));
    std::array<std::byte,1> out{};
    CHECK(r1->read(0,out) && out == payload);
    r1.reset(); CHECK(a.stats().slab_live == 1);
    r2.reset(); CHECK(a.stats().slab_live == 0);
    auto fresh = a.allocate(1); CHECK(fresh && !a.acquire(*h,Mode::read));
    { auto r = a.acquire(*fresh,Mode::read); CHECK(r && r->read(0,out) && out[0] == std::byte{0}); }
    CHECK(a.destroy(*fresh));
    // Exhaust 3-bit allocator generation. No stale handle can resurrect.
    for (unsigned i = 0; i < 5; ++i) {
        auto n = a.allocate(1); CHECK(n && !a.acquire(*h,Mode::read)); CHECK(a.destroy(*n));
    }
    CHECK(!a.allocate(1) && a.stats().slab_live == 0);
    std::optional<Heap::Lease> saved;
    { Heap c(config(),4096); auto q = c.allocate(1); CHECK(q);
      saved = c.acquire(*q,Mode::write); CHECK(saved && saved->write(0,payload)); }
    CHECK(saved && saved->read(0,out) && out == payload);
    saved.reset();
    // STOP with two independent slots: reclaim only the unpinned one.
    { Heap c(config(),4096); auto x=c.allocate(1), y=c.allocate(1); CHECK(x && y);
      auto lease=c.acquire(*x,Mode::write); CHECK(lease && lease->write(0,payload));
      auto moved=std::move(*lease);
      CHECK(!lease->read(0,out) && !lease->write(0,payload));
      c.stop(); c.stop();
      CHECK(!c.stats().open && c.stats().slab_live==1 && c.stats().draining==1);
      CHECK(!c.allocate(1) && !c.acquire(*x,Mode::read) && !c.acquire(*y,Mode::read));
      CHECK(moved.read(0,out) && out==payload);
      CHECK(!moved.read(std::numeric_limits<std::size_t>::max(),out));
      moved.reset(); moved.reset();
      CHECK(c.stats().slab_live==0 && c.stats().draining==0 && !c.stats().poisoned);
    }
    // Unwinding a live write lease must release it before subsequent admission.
    { Heap c(config(),4096); auto q=c.allocate(1); CHECK(q);
      try { auto lease=c.acquire(*q,Mode::write); CHECK(lease && lease->write(0,payload)); throw 7; }
      catch(int n) { CHECK(n==7); }
      auto next=c.acquire(*q,Mode::read); CHECK(next && next->read(0,out) && out==payload);
    }
    // Nested independent leases must both unwind after STOP, while a denied
    // inner conflicting acquisition must leave the outer lease intact.
    for (unsigned i=0;i<128;++i) {
        Heap c(config(),4096); auto a=c.allocate(4), b=c.allocate(4);
        CHECK(a && b);
        std::array<std::byte,1> value{static_cast<std::byte>(i)};
        bool caught=false;
        try {
            auto x=c.acquire(*a,Mode::write); CHECK(x && x->write(0,value));
            CHECK(!c.acquire(*a,Mode::read));
            CHECK(c.stats().slab_live==2 && c.stats().open);
            auto y=c.acquire(*b,Mode::read); CHECK(y);
            c.stop();
            CHECK(c.stats().slab_live==2 && c.stats().draining==2);
            CHECK(x->read(0,out) && out==value);
            CHECK(y->read(0,out) && out[0]==std::byte{0});
            throw i;
        } catch(unsigned n) { CHECK(n==i); caught=true; }
        CHECK(caught && !c.stats().open && c.stats().slab_live==0 &&
              c.stats().draining==0 && !c.stats().poisoned);
    }
    // Two concurrent readers must independently pin storage; STOP cannot
    // reclaim it until both release. Writer admission is denied while pinned.
    for (unsigned i = 0; i < 100; ++i) {
        Heap c(config(1),4096); auto q=c.allocate(1); CHECK(q);
        { auto writer=c.acquire(*q,Mode::write); CHECK(writer && writer->write(0,payload)); }
        std::barrier pinned(3), after_stop(3), first_released(2), final_release(2);
        auto reader = [&](bool first) {
            auto lease=c.acquire(*q,Mode::read); CHECK(lease);
            pinned.arrive_and_wait(); after_stop.arrive_and_wait();
            std::array<std::byte,1> bytes{}; CHECK(lease->read(0,bytes) && bytes==payload);
            if (first) { lease.reset(); first_released.arrive_and_wait(); }
            else { final_release.arrive_and_wait(); lease.reset(); }
        };
        std::thread r0(reader,true), r1(reader,false);
        pinned.arrive_and_wait();
        CHECK(!c.acquire(*q,Mode::write));
        c.stop(); CHECK(c.stats().slab_live==1 && c.stats().draining==1);
        after_stop.arrive_and_wait(); first_released.arrive_and_wait();
        CHECK(c.stats().slab_live==1 && c.stats().draining==1);
        final_release.arrive_and_wait(); r0.join(); r1.join();
        CHECK(c.stats().slab_live==0 && c.stats().draining==0 && !c.stats().poisoned);
    }
    // Deterministic both-order controls, followed by real concurrent races.
    unsigned acquired = 0, rejected = 0;
    for (unsigned i = 0; i < 300; ++i) {
        Heap c(config(),4096); auto q = c.allocate(1); CHECK(q);
        { auto writer = c.acquire(*q,Mode::write); CHECK(writer && writer->write(0,payload)); }
        std::barrier gate(2);
        bool won = false;
        std::thread reader([&] {
            gate.arrive_and_wait();
            auto lease = c.acquire(*q,Mode::read);
            won = bool(lease);
            if (lease) { std::array<std::byte,1> bytes{}; CHECK(lease->read(0,bytes) && bytes == payload); }
        });
        gate.arrive_and_wait();
        if (i % 2) c.stop(); else CHECK(c.destroy(*q));
        reader.join();
        acquired += won; rejected += !won;
        CHECK(!c.acquire(*q,Mode::read) && c.stats().slab_live == 0 && !c.stats().poisoned);
    }
    CHECK(acquired + rejected == 300);
    std::printf("ACTOR_SLAB_TEMPORAL_PASS races=300 acquired=%u rejected=%u\n",acquired,rejected);
    std::printf("ACTOR_SLAB_TEMPORAL_PASS races=300 dual_reader_stop=100 nested_stop_unwind=128 acquired=%u rejected=%u\n",acquired,rejected);
}
