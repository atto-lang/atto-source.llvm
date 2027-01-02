// ActorSlabHeap: bounded size-class actor allocator, Offset32 + Handle32.
// Runs on 64-bit and 32-bit hosts (see tests/native_heap_pointer_width_gate.rs).
#include "oreslang/runtime/ActorSlabHeap.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

using oreslang::runtime::ActorSlabHeap;
using oreslang::runtime::ActorSlabHeapConfig;
using oreslang::runtime::CompressedActorRef;
using oreslang::runtime::SlabStatus;
using Ref = ActorSlabHeap::Ref;

static_assert(sizeof(Ref) == 4, "guest Offset32 references are 4 bytes on every host");
static_assert(sizeof(ActorSlabHeap::Handle32) == 4, "guest Handle32 references are 4 bytes on every host");

static int checks = 0;
#define REQUIRE(cond) do { ++checks; if (!(cond)) { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::exit(1); } } while (0)

static ActorSlabHeapConfig config(std::size_t reserve, std::size_t budget,
                                  std::uint32_t handles = 0, std::uint32_t gen_bits = 0) {
    ActorSlabHeapConfig c;
    c.reserve_bytes = reserve;
    c.budget_bytes = budget;
    c.commit_granule = 64 * 1024;
    c.handle_capacity = handles;
    c.handle_generation_bits = gen_bits;
    return c;
}

static Ref forge(std::uint32_t word) {
    return Ref::from_storage(word);
}

// With the option on, freed runs join their neighbours on both sides.
static void free_runs_coalesce() {
    const std::array<std::array<int, 3>, 6> orders{{{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}}};
    for (const auto& order : orders) {
        auto both_ways = config(1 << 20, 64 * 1024);
        both_ways.merge_free_runs_backwards = true;
        ActorSlabHeap heap(both_ways);
        std::array<Ref, 3> runs;
        for (auto& run : runs) {
            const auto made = heap.allocate(5 * 4096 - 64); // 5 pages each, 15 of 16
            REQUIRE(made);
            run = made.value;
        }
        REQUIRE(heap.allocate(5 * 4096).status == SlabStatus::BudgetExceeded);
        for (const int i : order) REQUIRE(heap.free(runs[static_cast<std::size_t>(i)]) == SlabStatus::Ok);
        const auto all = heap.allocate(15 * 4096 - 64);
        REQUIRE(all);
        REQUIRE(heap.free(all.value) == SlabStatus::Ok);
        // Take part of the run and give it back: the rest is still one piece.
        const auto part = heap.allocate(3 * 4096), small = heap.allocate(16);
        REQUIRE(part && small);
        REQUIRE(heap.free(part.value) == SlabStatus::Ok && heap.free(small.value) == SlabStatus::Ok);
        heap.trim();
        REQUIRE(heap.allocate(15 * 4096 - 64));
    }
}
// A large reservation costs nothing until its pages are used.
static void page_table_grows_with_use() {
    ActorSlabHeap heap(config(64 << 20, 64 << 20));
    REQUIRE(heap.ok() && heap.stats().metadata_bytes < 1024);
    std::vector<Ref> refs;
    for (int i = 0; i < 2000; ++i) {
        const auto made = heap.allocate(4000);
        REQUIRE(made);
        std::memset(heap.resolve(made.value, 4000).value, i & 0xff, 4000);
        refs.push_back(made.value);
    }
    for (std::size_t i = 0; i < refs.size(); ++i) {
        REQUIRE(*static_cast<unsigned char*>(heap.resolve(refs[i], 4000).value) == (i & 0xff));
        REQUIRE(heap.free(refs[i]) == SlabStatus::Ok);
    }
    REQUIRE(heap.stats().live_objects == 0 && heap.stats().live_block_bytes == 0);
}
#if ORES_SLAB_HEAP_ASAN
static void sanitizer_sees_freed_blocks() {
    ActorSlabHeap heap(config(1 << 20, 1 << 20));
    for (const std::size_t bytes : {std::size_t{48}, std::size_t{9000}}) {
        const auto keep = heap.allocate(bytes), gone = heap.allocate(bytes);
        REQUIRE(keep && gone);
        auto* data = static_cast<char*>(heap.resolve(gone.value, bytes).value);
        REQUIRE(!__asan_address_is_poisoned(data + bytes - 1));
        REQUIRE(heap.free(gone.value) == SlabStatus::Ok);
        REQUIRE(__asan_address_is_poisoned(data + bytes - 1));
        REQUIRE(!__asan_address_is_poisoned(heap.resolve(keep.value, bytes).value));
        REQUIRE(heap.allocate(bytes) && !__asan_address_is_poisoned(data + bytes - 1));
    }
}
#endif

static void basic_and_classes() {
    ActorSlabHeap heap(config(1 << 20, 1 << 20));
    REQUIRE(heap.ok());
    REQUIRE(heap.stats().committed_bytes == 0); // nothing committed up front
    auto a = heap.allocate(24);
    REQUIRE(a);
    auto p = heap.resolve(a.value, 24);
    REQUIRE(p);
    for (int i = 0; i < 24; ++i) REQUIRE(static_cast<unsigned char*>(p.value)[i] == 0);
    std::memset(p.value, 0xAB, 24);
    REQUIRE(heap.resolve(a.value, 32));                   // 24 -> 32-byte class
    REQUIRE(heap.resolve(a.value, 33).status == SlabStatus::InvalidSize);
    REQUIRE(heap.free(a.value) == SlabStatus::Ok);
    REQUIRE(heap.free(a.value) == SlabStatus::InvalidRef); // double free
    REQUIRE(heap.resolve(a.value, 1).status == SlabStatus::InvalidRef);

    REQUIRE(heap.allocate(0).status == SlabStatus::InvalidSize);
    REQUIRE(heap.allocate(8, 3).status == SlabStatus::InvalidAlignment);
    REQUIRE(heap.allocate(8, 128).status == SlabStatus::InvalidAlignment);
    for (std::size_t align : {8u, 16u, 32u, 64u}) {
        for (std::size_t size : {1u, 17u, 50u, 100u, 700u, 2048u}) {
            auto r = heap.allocate(size, align);
            REQUIRE(r);
            auto q = heap.resolve(r.value, size);
            REQUIRE(q);
            REQUIRE(reinterpret_cast<std::uintptr_t>(q.value) % align == 0);
            REQUIRE(heap.free(r.value) == SlabStatus::Ok);
        }
    }
    REQUIRE(heap.stats().live_objects == 0);
}

static void page_packing_and_reuse() {
    ActorSlabHeap heap(config(1 << 20, 1 << 20));
    std::vector<Ref> refs;
    for (int i = 0; i < 252; ++i) refs.push_back(heap.allocate(16).value);
    REQUIRE(heap.stats().live_pages == 1);      // 252 x 16 B fit one 4 KiB page
    refs.push_back(heap.allocate(16).value);
    REQUIRE(heap.stats().live_pages == 2);
    const auto committed = heap.stats().committed_bytes;
    for (Ref r : refs) REQUIRE(heap.free(r) == SlabStatus::Ok);
    REQUIRE(heap.stats().live_pages == 0);
    REQUIRE(heap.stats().free_pages == 2);
    // Freed pages serve OTHER size classes without committing more memory.
    std::vector<Ref> big;
    for (int i = 0; i < 4; ++i) big.push_back(heap.allocate(1000).value);
    REQUIRE(heap.stats().committed_bytes == committed);
    for (Ref r : big) REQUIRE(heap.free(r) == SlabStatus::Ok);
}

static void forged_and_interior_refs() {
    ActorSlabHeap heap(config(1 << 20, 1 << 20));
    auto a = heap.allocate(32).value;
    REQUIRE(heap.free(forge(a.storage() + 1)) == SlabStatus::InvalidRef); // interior (+8 B)
    REQUIRE(heap.free(forge(0)) == SlabStatus::InvalidRef);               // null
    REQUIRE(heap.free(forge(1)) == SlabStatus::InvalidRef);               // page header
    REQUIRE(heap.free(forge(0xFFFFFFFFu)) == SlabStatus::InvalidRef);     // beyond reserve
    REQUIRE(heap.free(forge(a.storage() + 512)) == SlabStatus::InvalidRef); // never carved

    // A large object's tail pages are payload. Fill them with bytes that look
    // like page headers; refs into them must still be rejected.
    auto big = heap.allocate(3 * 4096).value;
    auto bp = heap.resolve(big, 3 * 4096);
    REQUIRE(bp);
    std::memset(bp.value, 0x01, 3 * 4096);
    const std::uint32_t tail_word = big.storage() + 4096 / 8; // next page + 64
    REQUIRE(heap.free(forge(tail_word)) == SlabStatus::InvalidRef);
    REQUIRE(heap.resolve(forge(tail_word), 1).status == SlabStatus::InvalidRef);
    REQUIRE(heap.free(big) == SlabStatus::Ok);
    REQUIRE(heap.free(a) == SlabStatus::Ok);
}

static void budget_is_failure_atomic() {
    ActorSlabHeap heap(config(1 << 20, 64 * 1024));
    std::vector<Ref> refs;
    SlabStatus last = SlabStatus::Ok;
    for (;;) {
        auto r = heap.allocate(512);
        if (!r) { last = r.status; break; }
        refs.push_back(r.value);
    }
    REQUIRE(last == SlabStatus::BudgetExceeded);
    REQUIRE(heap.stats().committed_bytes == 64 * 1024);
    const auto before = heap.stats();
    REQUIRE(heap.allocate(512).status == SlabStatus::BudgetExceeded);
    REQUIRE(heap.allocate(100000).status == SlabStatus::BudgetExceeded);
    REQUIRE(heap.stats().live_objects == before.live_objects);
    REQUIRE(heap.stats().live_pages == before.live_pages);
    // Every surviving object is intact and the heap keeps working.
    for (Ref r : refs) REQUIRE(heap.resolve(r, 512));
    REQUIRE(heap.free(refs.back()) == SlabStatus::Ok);
    REQUIRE(heap.allocate(512));
}

static void handles_fifo_stale_and_quarantine() {
    ActorSlabHeap heap(config(1 << 20, 1 << 20, 4));
    REQUIRE(heap.ok());
    REQUIRE(heap.handle_slot_bits() == 3);           // capacity-sized, not a fixed 20/12
    REQUIRE(heap.handle_max_generation() == (1u << 29) - 1);
    auto slot = [&](ActorSlabHeap::Handle32 h) { return h.word & 7u; };
    auto a = heap.allocate_handle(40).value;
    auto b = heap.allocate_handle(40).value;
    REQUIRE(slot(a) == 1 && slot(b) == 2);
    REQUIRE(heap.free_handle(a) == SlabStatus::Ok);
    REQUIRE(heap.resolve_handle(a).status == SlabStatus::StaleHandle);
    REQUIRE(heap.free_handle(a) == SlabStatus::StaleHandle);
    // FIFO: the freed slot goes to the back, behind slots 3 and 4.
    auto c = heap.allocate_handle(40).value;
    auto d = heap.allocate_handle(40).value;
    auto e = heap.allocate_handle(40).value;
    REQUIRE(slot(c) == 3 && slot(d) == 4 && slot(e) == 1);
    REQUIRE(!(e == a)); // same slot, new generation
    REQUIRE(heap.allocate_handle(40).status == SlabStatus::HandleTableFull);
    for (auto h : {b, c, d, e}) REQUIRE(heap.free_handle(h) == SlabStatus::Ok);

    // Generation exhaustion: 2 generation bits = generations 1..3, then quarantine.
    ActorSlabHeap small(config(1 << 20, 1 << 20, 2, 2));
    REQUIRE(small.ok() && small.handle_max_generation() == 3);
    int allocations = 0;
    for (;;) {
        auto h = small.allocate_handle(16);
        if (!h) { REQUIRE(h.status == SlabStatus::HandleTableFull); break; }
        ++allocations;
        REQUIRE(small.free_handle(h.value) == SlabStatus::Ok);
    }
    REQUIRE(allocations == 2 * 3);                 // every slot used every generation
    REQUIRE(small.stats().quarantined_handles == 2);
    REQUIRE(small.allocate(16));                   // Offset32 path unaffected
    ActorSlabHeap bad(config(1 << 20, 1 << 20, 4, 30)); // 3 slot bits + 30 > 32
    REQUIRE(!bad.ok());
}

static void handle_table_requires_live_entry() {
    ActorSlabHeap heap(config(1 << 20, 1 << 20, 3, 12));
    REQUIRE(heap.ok());
    const auto bits = heap.handle_slot_bits();
    for (std::uint32_t generation = 1; generation <= 4095; ++generation) {
        for (std::uint32_t slot = 1; slot <= 3; ++slot) {
            const ActorSlabHeap::Handle32 candidate{(generation << bits) | slot};
            const auto before = heap.stats();
            REQUIRE(heap.resolve_handle(candidate).status == SlabStatus::StaleHandle);
            REQUIRE(heap.free_handle(candidate) == SlabStatus::StaleHandle);
            REQUIRE(heap.stats().live_objects == before.live_objects);
            REQUIRE(heap.stats().committed_bytes == before.committed_bytes);
            auto issued = heap.allocate_handle(32);
            REQUIRE(issued && issued.value == candidate);
            auto ref = heap.resolve_handle(issued.value);
            REQUIRE(ref);
            auto payload = heap.resolve(ref.value, 32);
            REQUIRE(payload);
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(payload.value);
            for (unsigned i = 0; i < 32; ++i) REQUIRE(bytes[i] == 0);
            std::memset(payload.value, 0x5a, 32);
            REQUIRE(heap.free_handle(issued.value) == SlabStatus::Ok);
            REQUIRE(heap.resolve_handle(issued.value).status == SlabStatus::StaleHandle);
        }
    }
    REQUIRE(heap.stats().quarantined_handles == 3);
    REQUIRE(heap.stats().live_objects == 0);
    REQUIRE(heap.allocate_handle(32).status == SlabStatus::HandleTableFull);
    std::puts("SLAB_LIVE_ENTRY_PASS generations=12285");
}

template<class Heap>
static void ownership_metadata_budget_profile() {
    constexpr std::size_t reserve = 1 << 20;
    constexpr std::size_t charge = reserve / Heap::kPageBytes * 48;
    auto c = config(reserve, reserve);
    c.ownership_metadata_budget = 0;
    Heap raw(c);
    REQUIRE(raw.ok() && raw.ownership_metadata_bytes() == 0);
    c.handle_capacity = 4;
    c.handle_generation_bits = 2;
    c.ownership_metadata_budget = charge - 1;
    Heap denied(c);
    REQUIRE(!denied.ok() && denied.ownership_metadata_bytes() == 0);
    c.ownership_metadata_budget = charge;
    Heap mixed(c);
    REQUIRE(mixed.ok());
    REQUIRE(mixed.ownership_metadata_reservation_bytes() == charge);
    REQUIRE(mixed.ownership_metadata_bytes() == charge);
    auto handle = mixed.allocate_handle(8192);
    REQUIRE(handle && mixed.ownership_metadata_bytes() == charge);
    REQUIRE(mixed.free_handle(handle.value) == SlabStatus::Ok);
    mixed.retire();
    REQUIRE(mixed.ownership_metadata_bytes() == 0 && mixed.ownership_metadata_reservation_bytes() == 0);
}
static void ownership_metadata_budget() {
    ownership_metadata_budget_profile<ActorSlabHeap>();
    ownership_metadata_budget_profile<oreslang::runtime::ActorSlabHeapSmall>();
    ownership_metadata_budget_profile<oreslang::runtime::BasicActorSlabHeap<2048>>();
    std::puts("OWNERSHIP_METADATA_BUDGET_PASS profiles=3");
}

static void scoped_heap_authority() {
    auto c = config(1 << 20, 1 << 20, 1, 2);
    ActorSlabHeap a(c), b(c);
    const auto x = a.allocate_scoped_handle(16);
    const auto y = b.allocate_scoped_handle(16);
    REQUIRE(x && y && x.value.word() == y.value.word());
    const auto before = b.stats();
    REQUIRE(b.resolve_scoped_handle(x.value).status == SlabStatus::InvalidRef);
    REQUIRE(b.free_scoped_handle(x.value) == SlabStatus::InvalidRef);
    REQUIRE(b.free_scoped_handle({}) == SlabStatus::InvalidRef);
    REQUIRE(b.stats().live_objects == before.live_objects);
    REQUIRE(b.resolve_scoped_handle(y.value));
    const auto alias = x.value;
    REQUIRE(a.free_scoped_handle(x.value) == SlabStatus::Ok);
    const auto z = a.allocate_scoped_handle(16);
    REQUIRE(z && a.free_scoped_handle(alias) == SlabStatus::StaleHandle);
    REQUIRE(a.resolve_scoped_handle(z.value));
    a.retire();
    REQUIRE(a.resolve_scoped_handle(z.value).status == SlabStatus::Retired);
    ActorSlabHeap restarted(c);
    const auto fresh = restarted.allocate_scoped_handle(16);
    REQUIRE(fresh && fresh.value.word() == x.value.word());
    REQUIRE(restarted.free_scoped_handle(x.value) == SlabStatus::InvalidRef);
    REQUIRE(restarted.resolve_scoped_handle(fresh.value));
    REQUIRE(sizeof(ActorSlabHeap::Handle32) == 4);
    std::puts("SCOPED_HEAP_AUTHORITY_PASS");
}

static void mixed_release_authority() {
    for (std::size_t size : {16u, 40u, 2048u, 3000u, 8192u}) {
        for (std::uint32_t capacity : {1u, 2u, 4u}) {
            auto c = config(1 << 20, 1 << 20, capacity, 2);
            c.commit_granule = 4096;
            ActorSlabHeap h(c);
            auto handle = h.allocate_handle(size);
            REQUIRE(handle);
            auto raw = h.resolve_handle(handle.value);
            REQUIRE(raw);
            auto bytes = h.resolve(raw.value, 1);
            REQUIRE(bytes);
            *static_cast<unsigned char*>(bytes.value) = 42;
            const auto before = h.stats();
            REQUIRE(h.free(raw.value) == SlabStatus::InvalidRef);
            REQUIRE(h.stats().live_objects == before.live_objects);
            REQUIRE(h.stats().live_pages == before.live_pages);
            REQUIRE(h.stats().committed_bytes == before.committed_bytes);
            REQUIRE(h.resolve_handle(handle.value));
            REQUIRE(*static_cast<unsigned char*>(h.resolve(raw.value, 1).value) == 42);
            auto ordinary = h.allocate(size);
            REQUIRE(ordinary && ordinary.value.storage() != raw.value.storage());
            REQUIRE(h.free(ordinary.value) == SlabStatus::Ok);
            REQUIRE(h.free_handle(handle.value) == SlabStatus::Ok);
            REQUIRE(h.resolve_handle(handle.value).status == SlabStatus::StaleHandle);
            auto replacement = h.allocate(size);
            REQUIRE(replacement);
            REQUIRE(h.free_handle(handle.value) == SlabStatus::StaleHandle);
            REQUIRE(*static_cast<unsigned char*>(h.resolve(replacement.value, 1).value) == 0);
            REQUIRE(h.free(replacement.value) == SlabStatus::Ok);
            REQUIRE(h.stats().live_objects == 0);
        }
    }
    std::puts("MIXED_HANDLE_RELEASE_PASS scenarios=15");
}

static void stress_fragmentation() {
    ActorSlabHeap heap(config(8 << 20, 8 << 20));
    struct Live { Ref ref; std::uint32_t bytes; std::uint8_t tag; };
    std::vector<Live> live;
    std::uint32_t lcg = 12345;
    auto next = [&] { lcg = lcg * 1664525u + 1013904223u; return lcg >> 8; };
    for (int op = 0; op < 200000; ++op) {
        if (live.empty() || next() % 100 < 55) {
            const std::uint32_t bytes = next() % 100 < 95 ? 1 + next() % 256 : 2049 + next() % 9000;
            auto r = heap.allocate(bytes);
            if (!r) { REQUIRE(r.status == SlabStatus::BudgetExceeded || r.status == SlabStatus::OutOfMemory); continue; }
            const auto tag = static_cast<std::uint8_t>(next());
            std::memset(heap.resolve(r.value, bytes).value, tag, bytes);
            live.push_back({r.value, bytes, tag});
        } else {
            const std::size_t i = next() % live.size();
            auto* bytes = static_cast<std::uint8_t*>(heap.resolve(live[i].ref, live[i].bytes).value);
            REQUIRE(bytes != nullptr);
            for (std::uint32_t k = 0; k < live[i].bytes; ++k) REQUIRE(bytes[k] == live[i].tag);
            REQUIRE(heap.free(live[i].ref) == SlabStatus::Ok);
            live[i] = live.back();
            live.pop_back();
        }
    }
    for (auto& l : live) REQUIRE(heap.free(l.ref) == SlabStatus::Ok);
    REQUIRE(heap.stats().live_objects == 0);
    REQUIRE(heap.stats().live_pages == 0);
}

static void caller_buffer_and_retire() {
    alignas(4096) static std::byte buffer[16 * 4096];
    ActorSlabHeap heap(buffer, sizeof(buffer), 8);
    REQUIRE(heap.ok());
    auto h = heap.allocate_handle(64).value;
    REQUIRE(heap.resolve_handle(h));
    ActorSlabHeap misaligned(buffer + 8, 4096 * 4);
    REQUIRE(!misaligned.ok());
    heap.retire();
    REQUIRE(heap.allocate(16).status == SlabStatus::Retired);
    REQUIRE(heap.resolve_handle(h).status == SlabStatus::Retired);
    for (std::byte b : buffer) REQUIRE(b == std::byte{0}); // scrubbed on STOP
    ActorSlabHeap mapped(config(1 << 20, 1 << 20));
    REQUIRE(mapped.allocate(100));
    mapped.trim();
    mapped.retire();
    REQUIRE(mapped.stats().committed_bytes == 0);
    REQUIRE(mapped.free(forge(1)) == SlabStatus::Retired);
}

// trim() gives free pages back to the OS, whose pages can be larger than those of
// the heap. Live blocks on both sides of a free run keep their bytes wherever the
// run starts and ends. Only an OS that clears such pages at once, as Linux does,
// can show a mistake here.
static void trim_keeps_neighbours() {
    using Heap = oreslang::runtime::ActorSlabHeapSmall;
    for (std::size_t lead = 0; lead < 8; ++lead) {
        for (std::size_t pages = 1; pages <= 24; ++pages) {
            Heap heap(config(1 << 20, 1 << 20));
            REQUIRE(heap.ok());
            for (std::size_t i = 0; i < lead; ++i) REQUIRE(heap.allocate(900)); // a page each
            const std::size_t size = 3000;
            const auto before = heap.allocate(size), hole = heap.allocate(pages * Heap::kPageBytes - 64),
                       after = heap.allocate(size);
            REQUIRE(before && hole && after);
            for (const auto ref : {before.value, after.value}) std::memset(heap.resolve(ref, size).value, 0x5a, size);
            REQUIRE(heap.free(hole.value) == SlabStatus::Ok);
            heap.trim();
            for (const auto ref : {before.value, after.value}) {
                const auto* bytes = static_cast<const unsigned char*>(heap.resolve(ref, size).value);
                for (std::size_t i = 0; i < size; ++i) REQUIRE(bytes[i] == 0x5a);
                REQUIRE(heap.free(ref) == SlabStatus::Ok);
            }
        }
    }
}

#if defined(ORES_SLAB_HEAP_HAS_MMAP)
// Region-pool slots are per-actor exclusive. A second STOP/release must not
// enqueue a still-live actor's region for another actor to acquire.
static void scoped_pool_rejects_stale_incarnations() {
    using Pool = oreslang::runtime::ActorHeapRegionPool;
    Pool pool(1, 64 * 1024, true);
    Pool foreign(1, 64 * 1024, true);
    Pool legacy(1, 64 * 1024);
    REQUIRE(pool.ok() && foreign.ok() && legacy.ok());
    REQUIRE(pool.acquire() == nullptr);
    REQUIRE(!legacy.acquire_scoped());
    const auto initial = pool.acquire_scoped();
    REQUIRE(initial);
    REQUIRE(pool.available() == 0);
    void* const first_address = pool.resolve_scoped(initial);
    REQUIRE(first_address != nullptr);
    REQUIRE(!pool.release(first_address));
    REQUIRE(foreign.resolve_scoped(initial) == nullptr);
    REQUIRE(legacy.resolve_scoped(initial) == nullptr);
    REQUIRE(pool.resolve_scoped(Pool::Lease{}) == nullptr);
    REQUIRE(!foreign.release_scoped(initial));
    REQUIRE(!legacy.release_scoped(initial));
    REQUIRE(!pool.release_scoped(Pool::Lease{}));
    {
        ActorSlabHeap actor(first_address, pool.slot_bytes());
        REQUIRE(actor.ok());
        const auto r = actor.allocate(64);
        REQUIRE(r);
        std::memset(actor.resolve(r.value,64).value, 0x5a,64);
        actor.retire();
    }
    REQUIRE(pool.release_scoped(initial));
    REQUIRE(pool.resolve_scoped(initial) == nullptr);
    REQUIRE(!pool.release_scoped(initial));
    for (unsigned i=0;i<4096;++i) {
        const auto live = pool.acquire_scoped();
        REQUIRE(live && pool.resolve_scoped(live) == first_address);
        REQUIRE(pool.resolve_scoped(initial) == nullptr);
        REQUIRE(!pool.release_scoped(initial));
        REQUIRE(!pool.release(pool.resolve_scoped(live)));
        REQUIRE(pool.available() == 0);
        REQUIRE(!pool.acquire_scoped());
        {
            ActorSlabHeap actor(pool.resolve_scoped(live),pool.slot_bytes());
            REQUIRE(actor.ok());
            const auto r = actor.allocate(64);
            REQUIRE(r);
            const auto* bytes=static_cast<const unsigned char*>(actor.resolve(r.value,64).value);
            for (unsigned j=0;j<64;++j) REQUIRE(bytes[j]==0);
            std::memset(actor.resolve(r.value,64).value,0x7f,64);
            actor.retire();
        }
        REQUIRE(pool.release_scoped(live));
        REQUIRE(pool.resolve_scoped(live) == nullptr);
        REQUIRE(!pool.release_scoped(live));
        REQUIRE(pool.available() == 1);
    }
    std::puts("SCOPED_POOL_PASS reuse=4096");
}

static void pool_rejects_double_release_and_forgery() {
    oreslang::runtime::ActorHeapRegionPool pool(3, 64 * 1024);
    REQUIRE(pool.ok());
    REQUIRE(pool.available() == 3);
    void* a = pool.acquire();
    void* b = pool.acquire();
    void* c = pool.acquire();
    REQUIRE(a && b && c && a != b && b != c && a != c);
    REQUIRE(pool.available() == 0);
    REQUIRE(pool.acquire() == nullptr);
    REQUIRE(pool.release(a));
    REQUIRE(pool.available() == 1);
    REQUIRE(!pool.release(a)); // duplicate while b/c still live
    REQUIRE(pool.available() == 1);
    REQUIRE(!pool.release(static_cast<std::byte*>(a) + 8)); // interior
    REQUIRE(!pool.release(nullptr));
    REQUIRE(!pool.release(reinterpret_cast<void*>(std::uintptr_t{1})));
    REQUIRE(pool.acquire() == a);
    REQUIRE(pool.acquire() == nullptr); // duplicate could have aliased a!
    REQUIRE(pool.release(b));
    REQUIRE(pool.release(c));
    REQUIRE(pool.release(a));
    REQUIRE(pool.available() == 3);
    void* d = pool.acquire();
    void* e = pool.acquire();
    void* f = pool.acquire();
    REQUIRE(d && e && f && d != e && e != f && d != f);
    REQUIRE(pool.release(d));
    REQUIRE(pool.release(e));
    REQUIRE(pool.release(f));
    REQUIRE(pool.available() == 3);
}
#endif

static void rejects_bad_config() {
    REQUIRE(!ActorSlabHeap(config(0, 0)).ok());
    REQUIRE(!ActorSlabHeap(config(1 << 20, 2 << 20)).ok()); // budget > reserve
}

// Small-actor profile: 1 KiB pages. Same words/encoding, smaller floor.
static void small_page_profile() {
    using Small = oreslang::runtime::ActorSlabHeapSmall;
    static_assert(Small::kPageBytes == 1024, "small profile is 1 KiB pages");
    Small heap(config(1 << 20, 1 << 20, 8));
    REQUIRE(heap.ok());
    std::vector<Ref> refs;
    for (int i = 0; i < 60; ++i) refs.push_back(heap.allocate(16).value);
    REQUIRE(heap.stats().live_pages == 2);      // 1 handle-table page + 60 x 16 B in one 1 KiB page
    refs.push_back(heap.allocate(16).value);
    REQUIRE(heap.stats().live_pages == 3);
    // 961..2048 B no longer fit a 1 KiB page: they must take the large path.
    auto mid = heap.allocate(1000);
    REQUIRE(mid);
    auto mp = heap.resolve(mid.value, 1000);
    REQUIRE(mp);
    std::memset(mp.value, 0x5A, 1000);
    REQUIRE(heap.free(mid.value) == SlabStatus::Ok);
    REQUIRE(heap.free(mid.value) == SlabStatus::InvalidRef);
    for (std::size_t align : {8u, 16u, 32u, 64u}) {
        auto r = heap.allocate(100, align);
        REQUIRE(r);
        REQUIRE(reinterpret_cast<std::uintptr_t>(heap.resolve(r.value, 100).value) % align == 0);
        REQUIRE(heap.free(r.value) == SlabStatus::Ok);
    }
    auto big = heap.allocate(3000).value;              // multi-page run of 1 KiB pages
    REQUIRE(heap.free(Ref::from_storage(big.storage() + 1024 / 8)) == SlabStatus::InvalidRef);
    REQUIRE(heap.free(big) == SlabStatus::Ok);
    for (Ref r : refs) REQUIRE(heap.free(r) == SlabStatus::Ok);
    REQUIRE(heap.stats().live_objects == 0);
    for (int i = 0; i < 4; ++i) REQUIRE(heap.allocate(500));   // reuses freed pages
    auto h = heap.allocate_handle(40);
    REQUIRE(h && heap.resolve_handle(h.value));
    REQUIRE(heap.free_handle(h.value) == SlabStatus::Ok);
    REQUIRE(heap.resolve_handle(h.value).status == SlabStatus::StaleHandle);
    // Same stress as the default profile, integrity-checked.
    Small s(config(8 << 20, 8 << 20));
    std::vector<std::pair<Ref, std::size_t>> live;
    std::uint32_t lcg = 777;
    auto next = [&] { lcg = lcg * 1664525u + 1013904223u; return lcg >> 8; };
    for (int op = 0; op < 50000; ++op) {
        if (live.empty() || next() % 100 < 55) {
            const std::size_t bytes = 1 + next() % 1500;
            auto r = s.allocate(bytes);
            if (!r) continue;
            std::memset(s.resolve(r.value, bytes).value, static_cast<int>(bytes & 0xFF), bytes);
            live.push_back({r.value, bytes});
        } else {
            const std::size_t i = next() % live.size();
            auto* b = static_cast<unsigned char*>(s.resolve(live[i].first, live[i].second).value);
            REQUIRE(b != nullptr);
            for (std::size_t k = 0; k < live[i].second; ++k) REQUIRE(b[k] == (live[i].second & 0xFF));
            REQUIRE(s.free(live[i].first) == SlabStatus::Ok);
            live[i] = live.back();
            live.pop_back();
        }
    }
    for (auto& l : live) REQUIRE(s.free(l.first) == SlabStatus::Ok);
    REQUIRE(s.stats().live_pages == 0);
    // The point of the profile: a tiny actor commits far less.
    Small tiny(config(1 << 20, 1 << 20));
    ActorSlabHeap tiny4k(config(1 << 20, 1 << 20));
    for (int i = 0; i < 10; ++i) { REQUIRE(tiny.allocate(16)); REQUIRE(tiny4k.allocate(16)); }
    REQUIRE(tiny.stats().live_pages * Small::kPageBytes < tiny4k.stats().live_pages * ActorSlabHeap::kPageBytes);
}

static void width_preflight() {
    for (std::uint32_t capacity : {8192u, 1u << 29, (1u << 29) + 1, (1u << 30) - 1}) {
        ActorSlabHeap rejected(config(64 * 1024, 64 * 1024, capacity));
        REQUIRE(!rejected.ok());
    }
    // Logical 4 KiB slab pages may share a larger physical OS page. A
    // hosted mapping must reject a budget below the physical commit unit.
    const long os_page = ::sysconf(_SC_PAGESIZE);
    REQUIRE(os_page > 0);
    const auto minimum_commit = std::max(ActorSlabHeap::kPageBytes,
                                         static_cast<std::size_t>(os_page));
    const auto reserve = std::max<std::size_t>(64 * 1024, minimum_commit);
    ActorSlabHeap below_page(config(reserve, minimum_commit - 1));
    REQUIRE(!below_page.ok());

    auto c = config(reserve, minimum_commit);
    c.commit_granule = std::numeric_limits<std::size_t>::max();
    ActorSlabHeap heap(c);
    REQUIRE(heap.ok());
    REQUIRE(heap.allocate(16));
    REQUIRE(heap.stats().committed_bytes == minimum_commit);
    const auto before = heap.stats();
    REQUIRE(heap.allocate(64 * 1024).status == SlabStatus::OutOfMemory);
    REQUIRE(heap.stats().live_objects == before.live_objects);
}

template<class Heap>
static void mixed_release_authority() {
    for (std::size_t size : {16u, 40u, 2048u, 3000u, 8192u}) {
        for (std::uint32_t capacity : {1u, 2u, 4u}) {
            Heap heap(config(1 << 20, 1 << 20, capacity, 2));
            REQUIRE(heap.ok());
            REQUIRE(heap.ownership_metadata_bytes() > 0);
            auto handle = heap.allocate_handle(size, 8);
            REQUIRE(handle);
            auto raw = heap.resolve_handle(handle.value);
            REQUIRE(raw);
            auto view = heap.resolve(raw.value, 1);
            REQUIRE(view);
            *static_cast<unsigned char*>(view.value) = 42;
            const auto before = heap.stats();
            REQUIRE(heap.free(raw.value) == SlabStatus::InvalidRef);
            REQUIRE(heap.stats().live_objects == before.live_objects);
            REQUIRE(heap.stats().live_pages == before.live_pages);
            REQUIRE(heap.stats().committed_bytes == before.committed_bytes);
            REQUIRE(heap.resolve_handle(handle.value));
            auto after = heap.resolve(raw.value, 1);
            REQUIRE(after && *static_cast<unsigned char*>(after.value) == 42);
            auto ordinary = heap.allocate(size, 8);
            REQUIRE(ordinary && ordinary.value.storage() != raw.value.storage());
            REQUIRE(heap.free(ordinary.value) == SlabStatus::Ok);
            REQUIRE(heap.free_handle(handle.value) == SlabStatus::Ok);
            REQUIRE(heap.resolve_handle(handle.value).status == SlabStatus::StaleHandle);
            auto replacement = heap.allocate(size, 8);
            REQUIRE(replacement);
            REQUIRE(heap.free_handle(handle.value) == SlabStatus::StaleHandle);
            auto fresh = heap.resolve(replacement.value, 1);
            REQUIRE(fresh && *static_cast<unsigned char*>(fresh.value) == 0);
            REQUIRE(heap.free(replacement.value) == SlabStatus::Ok);
            REQUIRE(heap.stats().live_objects == 0);
        }
    }
    Heap raw_only(config(1 << 20, 1 << 20));
    REQUIRE(raw_only.ok() && raw_only.ownership_metadata_bytes() == 0);
}

// Identical bounded history inventory to Java #2763 and Rust #1090.
static void actual_handle_history_refinement() {
    using H = ActorSlabHeap::Handle32;
    std::uint64_t comparisons = 0;
    auto history = [&](const std::vector<unsigned>& ops, bool exhaust) {
        auto c = config(16384, 16384, 2, 2);
        c.commit_granule = 4096;
        ActorSlabHeap heap(c);
        REQUIRE(heap.ok());
        REQUIRE(heap.handle_slot_bits() == 2 && heap.handle_max_generation() == 3);
        std::vector<std::uint32_t> queue{1,2}, active;
        std::array<std::uint32_t,3> issued{};
        bool retired = false;
        auto snapshot = [&] {
            const auto t = heap.stats();
            return std::array<std::uint64_t,10>{t.reserved_bytes,t.committed_bytes,t.metadata_bytes,
                t.live_block_bytes,t.live_objects,t.live_pages,t.free_pages,t.quarantined_handles,
                heap.ownership_metadata_bytes(),heap.ownership_metadata_reservation_bytes()};
        };
        for (unsigned op : ops) {
            const auto before = snapshot();
            if (op == 0) {
                const auto r = heap.allocate_handle(16,8);
                if (retired || queue.empty()) {
                    REQUIRE(r.status == (retired ? SlabStatus::Retired : SlabStatus::HandleTableFull));
                    REQUIRE(snapshot() == before);
                } else {
                    const auto slot = queue.front(); queue.erase(queue.begin());
                    const auto expected = 4 * (++issued[slot]) + slot;
                    REQUIRE(r && r.value.word == expected);
                    active.push_back(expected);
                }
            } else if (op == 1 || op == 2) {
                if (active.empty()) {
                    REQUIRE(heap.free_handle(H{0}) == (retired ? SlabStatus::Retired : SlabStatus::InvalidRef));
                    REQUIRE(snapshot() == before);
                } else {
                    const auto i = op == 1 ? active.begin() : active.end()-1;
                    const auto word = *i;
                    if (retired) {
                        REQUIRE(heap.free_handle(H{word}) == SlabStatus::Retired);
                        REQUIRE(snapshot() == before);
                    } else {
                        REQUIRE(heap.free_handle(H{word}) == SlabStatus::Ok);
                        active.erase(i);
                        const auto slot = word % 4;
                        if (issued[slot] < 3) queue.push_back(slot);
                    }
                }
            } else if (op == 3) {
                REQUIRE(heap.free_handle(H{0}) == (retired ? SlabStatus::Retired : SlabStatus::InvalidRef));
                REQUIRE(snapshot() == before);
            } else if (op == 4) {
                const auto expected = retired ? SlabStatus::Retired : queue.empty() ? SlabStatus::HandleTableFull : SlabStatus::InvalidSize;
                REQUIRE(heap.allocate_handle(0,8).status == expected);
                REQUIRE(snapshot() == before);
            } else if (op == 5) {
                heap.retire(); retired = true;
            } else { REQUIRE(false); }
            std::uint32_t first = 0;
            for (std::uint32_t g=1; g<=3; ++g) for (std::uint32_t slot=1; slot<=2; ++slot) {
                const auto word = 4*g+slot;
                bool live = false;
                for (auto w : active) if (w == word) live = true;
                const auto r = heap.resolve_handle(H{word});
                REQUIRE(r.status == (retired ? SlabStatus::Retired : live ? SlabStatus::Ok : SlabStatus::StaleHandle));
                if (!retired && live) {
                    REQUIRE(r.value.storage() != 0 && r.value.storage() != first);
                    first = r.value.storage();
                }
                ++comparisons;
            }
            REQUIRE(heap.stats().live_objects == (retired ? 0 : active.size()));
        }
        if (exhaust) {
            REQUIRE(heap.stats().quarantined_handles == 2);
            REQUIRE(heap.stats().live_objects == 0);
        }
    };
    for (unsigned n=0; n<7776; ++n) {
        unsigned v=n; std::vector<unsigned> ops(5);
        for (auto& op : ops) { op=v%6; v/=6; }
        history(ops,false);
    }
    history({0,1,0,1,0,1,0,1,0,1,0,1,0},true);
    REQUIRE(comparisons == 233358);
    std::puts("HANDLE_HISTORY_PASS histories=7776 directed=1 comparisons=233358");
}

int main() {
    mixed_release_authority<ActorSlabHeap>();
    mixed_release_authority<oreslang::runtime::BasicActorSlabHeap<2048>>();
    mixed_release_authority<oreslang::runtime::ActorSlabHeapSmall>();
    actual_handle_history_refinement();
    width_preflight();
    free_runs_coalesce();
    page_table_grows_with_use();
#if ORES_SLAB_HEAP_ASAN
    sanitizer_sees_freed_blocks();
#endif
    basic_and_classes();
    page_packing_and_reuse();
    forged_and_interior_refs();
    budget_is_failure_atomic();
    handles_fifo_stale_and_quarantine();
    handle_table_requires_live_entry();
    ownership_metadata_budget();
    scoped_heap_authority();
    mixed_release_authority();
    stress_fragmentation();
    caller_buffer_and_retire();
    trim_keeps_neighbours();
#if defined(ORES_SLAB_HEAP_HAS_MMAP)
    pool_rejects_double_release_and_forgery();
    scoped_pool_rejects_stale_incarnations();
#endif
    rejects_bad_config();
    small_page_profile();
    std::printf("PASS actor slab heap: %d checks, %zu-bit host, 4-byte Offset32/Handle32\n",
                checks, sizeof(void*) * 8);
    return 0;
}
