// Trusted host composition regression, not production scheduler or guest lowering.
// The metadata resource belongs to the supervisor scope, never the payload heap.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#ifdef ATTO_FORGE_HEAP
#include "runtime/actor_arena.hpp"
#include <optional>
#else
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#endif
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory_resource>

namespace {
void check(bool v) { if (!v) std::abort(); }

class MetadataResource final : public std::pmr::memory_resource {
    alignas(std::max_align_t) std::array<std::byte,4096> bytes_{};
    std::pmr::monotonic_buffer_resource backing_{
        bytes_.data(), bytes_.size(), std::pmr::null_memory_resource()};
public:
    std::size_t allocations = 0, releases = 0;
private:
    void* do_allocate(std::size_t n, std::size_t a) override {
        auto* p = backing_.allocate(n,a);
        ++allocations;
        return p;
    }
    void do_deallocate(void* p, std::size_t n, std::size_t a) override {
        ++releases;
        backing_.deallocate(p,n,a);
    }
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }
};

void one_lifecycle(std::uint64_t actor) {
    using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
    MetadataResource metadata;
    Fence::Ticket weak;
    Fence::Execution execution;
    {
        Fence fence(std::allocator_arg,
                    std::pmr::polymorphic_allocator<std::byte>(&metadata), 1);
        auto pending = fence.try_register_continuation(1);
        auto runnable = fence.try_register_continuation(1);
        check(pending.status == Fence::AdmissionStatus::accepted);
        check(runnable.status == Fence::AdmissionStatus::accepted);
        weak = pending.ticket;
        execution = fence.try_claim(runnable.ticket);
        check(execution.valid());
#ifdef ATTO_FORGE_HEAP
        std::optional<oresforge::runtime::ActorArena> heap;
        heap.emplace(actor, 1);
        auto turn = heap->begin_turn(actor, 1);
        auto slot = heap->allocate(turn, 8);
        const std::array<std::byte,8> payload{std::byte{42}};
        std::array<std::byte,8> observed{};
        heap->write(turn, slot, payload);
        heap->read(turn, slot, observed);
        check(observed == payload);
#else
        auto* heap = ores_actor_i64_heap_open(actor,1,2);
        check(heap != nullptr);
        auto turn = ores_actor_i64_heap_enter(heap,actor,1);
        auto slot = ores_actor_i64_heap_new(heap,turn,42);
        check(ores_actor_i64_heap_read(heap,turn,slot) == 42);
        auto loan = ores_actor_i64_heap_borrow(heap,turn,slot);
#endif
        check(fence.close() && !fence.retirement_ready());
        check(!weak.active() && execution.valid());
#ifdef ATTO_FORGE_HEAP
        // End the actual carrier turn before retiring its arena.
        heap->end_turn(turn);
#else
        // Native retirement is logical while the real borrow remains.
        ores_actor_i64_heap_retire(heap);
        check(ores_actor_i64_heap_try_destroy(heap) == 0);
        ores_actor_i64_heap_leave(heap,turn);
        check(ores_actor_i64_heap_try_destroy(heap) == 0);
        ores_actor_i64_heap_release(heap,loan);
#endif
        check(execution.close() && fence.retirement_ready());
#ifdef ATTO_FORGE_HEAP
        heap->retire();
        heap.reset();
#else
        check(ores_actor_i64_heap_try_destroy(heap) == 1);
        heap = nullptr;
#endif
        // The real payload heap has been destroyed; metadata is independent.
        check(!weak.active() && metadata.releases == 0);
    }
    check(metadata.allocations > 0 && metadata.releases == 0);
    check(!weak.active());
    weak = {};
    check(metadata.allocations == metadata.releases);
}
}

int main() {
    constexpr unsigned rounds = 1000;
    for (unsigned i=0; i<rounds; ++i) one_lifecycle(i+1);
#ifdef ATTO_FORGE_HEAP
    std::cout << "HEAP_METADATA_LIFETIME_PASS backend=forge rounds=" << rounds << '\n';
#else
    std::cout << "HEAP_METADATA_LIFETIME_PASS backend=llvm rounds=" << rounds << '\n';
#endif
}
