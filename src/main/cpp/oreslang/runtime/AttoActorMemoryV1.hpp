#pragma once

// The private memory of one general actor incarnation: its state, its text,
// every saved frame, and the records, strings and arrays its turns create, in
// one 32-bit actor heap (spec chapter 27, section 1).
//
// The heap's base address never moves while the actor lives, so compiled code
// may keep pointers into a saved frame. Everything the runtime itself stores
// about a block is a 32-bit offset. Only the actor's own turn may call this.

#include "oreslang/runtime/ActorSlabHeap.hpp"
#include "oreslang/runtime/AttoRegionMemoryV1.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <string_view>

namespace atto::runtime {

class ActorMemory {
  public:
    // Reserved address space; pages are committed as they are needed. A 32-bit
    // host has too little address space to reserve more for every actor.
    static constexpr size_t limit = sizeof(void *) == 4 ? size_t{1} << 20 : size_t{64} << 20;
    // The smallest actor takes up to 80 KiB, whole pages of the host included.
    static constexpr size_t least = size_t{128} << 10;

  private:
    // Most actors are small, and a 4 KiB page for each block size would cost
    // more than what they store.
    using Heap = oreslang::runtime::ActorSlabHeapSmall;
    using Ref = Heap::Ref;
    // One field: a number, or the offset (low half) and length of a text. An
    // empty text is zero.
    using Cell = uint64_t;

    Heap heap_;
    size_t fields_ = 0;
    // Two rows: what the running turn sees, then the last committed values.
    Cell *live_ = nullptr, *committed_ = nullptr;
    Cell *stored_ = nullptr; // after a restart: replaces what the initializer writes
    uint32_t stored_block_ = 0;

    static inline size_t actor_limit_ = limit;
    static inline std::optional<oreslang::runtime::SlabSharedBudget> total_;

    static oreslang::runtime::ActorSlabHeapConfig config() {
        oreslang::runtime::ActorSlabHeapConfig config;
        config.reserve_bytes = (actor_limit_ + least - 1) / least * least; // whole pages of any host
        config.budget_bytes = actor_limit_;
        config.merge_free_runs_backwards = true;
        config.shared_budget = total_ ? &*total_ : nullptr;
        return config;
    }
    AttoRegionMemoryV1 regions_;
    ActorMemory() : heap_(config()) {
        regions_.context = this;
        regions_.allocate = [](void *self, size_t bytes) -> void * {
            uint32_t block = 0;
            return static_cast<ActorMemory *>(self)->allocate(bytes, block);
        };
        regions_.release = [](void *self, void *data) {
            auto &memory = *static_cast<ActorMemory *>(self);
            memory.release(memory.heap_.reference(data).storage());
        };
    }

    void *allocate(size_t bytes, uint32_t &block) {
        const auto ref = heap_.allocate(bytes, 16);
        if (!ref)
            return nullptr;
        block = ref.value.storage();
        return heap_.resolve(ref.value, bytes).value;
    }
    void release(uint32_t block) {
        if (heap_.free(Ref::from_storage(block)) != oreslang::runtime::SlabStatus::Ok)
            std::abort(); // the runtime's own bookkeeping is wrong
    }
    void release_text(Cell cell) {
        if (cell)
            release(static_cast<uint32_t>(cell));
    }
    std::string_view view(Cell cell) const {
        if (!cell)
            return {};
        const size_t bytes = cell >> 32;
        const auto data = heap_.resolve(Ref::from_storage(static_cast<uint32_t>(cell)), bytes);
        if (!data)
            std::abort();
        return {static_cast<const char *>(data.value), bytes};
    }
    bool store(std::string_view text, Cell &out) {
        out = 0;
        if (text.empty())
            return true;
        uint32_t block = 0;
        void *data = text.size() <= limit ? allocate(text.size(), block) : nullptr;
        if (!data)
            return false;
        std::memcpy(data, text.data(), text.size());
        out = Cell{block} | static_cast<Cell>(text.size()) << 32;
        return true;
    }

  public:
    // The operator's limits: for one actor, and for all of them together (0 for
    // none). Only before the first actor exists. False for a limit that no
    // actor could start with, or one that is past what a heap can hold.
    static bool set_limits(size_t actor, size_t total) {
        if (actor < least || actor > limit || (total && total < least))
            return false;
        actor_limit_ = actor;
        total_.reset();
        if (total)
            total_.emplace(total);
        return true;
    }
    static size_t total_bytes() { return total_ ? total_->used() : 0; }

    // Null when the process is out of memory or address space, or at its limit.
    static std::unique_ptr<ActorMemory> create(size_t fields) {
        std::unique_ptr<ActorMemory> memory(new (std::nothrow) ActorMemory());
        if (!memory || !memory->heap_.ok())
            return nullptr;
        if (fields) {
            uint32_t block = 0;
            memory->live_ = static_cast<Cell *>(memory->allocate(2 * fields * sizeof(Cell), block));
            if (!memory->live_)
                return nullptr;
            memory->committed_ = memory->live_ + fields;
            memory->fields_ = fields;
        }
        return memory;
    }

    size_t fields() const { return fields_; }
    size_t live_bytes() const { return heap_.stats().live_block_bytes; }
    size_t committed_bytes() const { return heap_.stats().committed_bytes; }

    int64_t number(size_t field) const { return static_cast<int64_t>(live_[field]); }
    void set_number(size_t field, int64_t value) { live_[field] = static_cast<Cell>(value); }
    std::string_view text(size_t field) const { return view(live_[field]); }
    int64_t committed_number(size_t field) const { return static_cast<int64_t>(committed_[field]); }
    std::string_view committed_text(size_t field) const { return view(committed_[field]); }
    // False, with the field unchanged, when the heap is full.
    bool set_text(size_t field, std::string_view text) {
        Cell next;
        if (!store(text, next))
            return false;
        if (live_[field] != committed_[field])
            release_text(live_[field]);
        live_[field] = next;
        return true;
    }

    template <class IsText> void commit(IsText is_text) { settle(committed_, live_, is_text); }
    template <class IsText> void rollback(IsText is_text) { settle(live_, committed_, is_text); }

    // Before `restart` of an actor whose memory ends with it. Otherwise one that
    // filled the limit of the process could never start again.
    void yield_to_next() { heap_.yield_shared_budget(); }

    // The next incarnation's memory: this one's committed values, both as the
    // current state and as the stored state. This memory does not change.
    template <class IsText> std::unique_ptr<ActorMemory> restart(IsText is_text) const {
        auto next = create(fields_);
        if (!next || !fields_)
            return next;
        next->stored_ = static_cast<Cell *>(next->allocate(fields_ * sizeof(Cell), next->stored_block_));
        if (!next->stored_)
            return nullptr;
        for (size_t i = 0; i < fields_; ++i) {
            if (!is_text(i))
                next->live_[i] = next->stored_[i] = committed_[i];
            else if (!next->store(view(committed_[i]), next->live_[i]) || !next->store(view(committed_[i]), next->stored_[i]))
                return nullptr;
            next->committed_[i] = next->live_[i];
        }
        return next;
    }
    // Both end the stored state: the fields take it over, or it is given up.
    template <class IsText> void take_stored(IsText is_text) {
        if (!stored_)
            return;
        for (size_t i = 0; i < fields_; ++i) {
            if (is_text(i) && live_[i] != committed_[i])
                release_text(live_[i]);
            live_[i] = stored_[i];
        }
        end_stored();
    }
    template <class IsText> void drop_stored(IsText is_text) {
        if (!stored_)
            return;
        for (size_t i = 0; i < fields_; ++i)
            if (is_text(i))
                release_text(stored_[i]);
        end_stored();
    }

    // Zeroed storage for one saved frame. It stays where it is until `block`
    // is released. Null when the heap is full.
    void *allocate_frame(size_t bytes, size_t alignment, uint32_t &block) {
        if (!bytes || bytes > limit || alignment > limit)
            return nullptr;
        if (alignment <= Heap::kMaxAlignment) {
            const auto ref = heap_.allocate(bytes, alignment);
            if (!ref)
                return nullptr;
            block = ref.value.storage();
            return heap_.resolve(ref.value, bytes).value;
        }
        const size_t room = bytes + alignment - Heap::kMaxAlignment;
        const auto ref = heap_.allocate(room, Heap::kMaxAlignment);
        if (!ref)
            return nullptr;
        block = ref.value.storage();
        const auto data = reinterpret_cast<uintptr_t>(heap_.resolve(ref.value, room).value);
        return reinterpret_cast<void *>((data + alignment - 1) & ~(uintptr_t{alignment} - 1));
    }
    void release_frame(uint32_t block) { release(block); }

    // For the record, string and array regions of this actor's turns. Valid as
    // long as this memory, so every frame has to be dropped first.
    const AttoRegionMemoryV1 *regions() const { return &regions_; }

  private:
    template <class IsText> void settle(Cell *to, const Cell *from, IsText is_text) {
        for (size_t i = 0; i < fields_; ++i) {
            if (to[i] != from[i] && is_text(i))
                release_text(to[i]);
            to[i] = from[i];
        }
    }
    void end_stored() {
        release(stored_block_);
        stored_ = nullptr;
        stored_block_ = 0;
    }
};

} // namespace atto::runtime
