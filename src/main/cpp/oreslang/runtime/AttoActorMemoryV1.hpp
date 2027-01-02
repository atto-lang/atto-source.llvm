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
#include <utility>
#include <vector>

namespace atto::runtime {

class ActorMemory {
  public:
    // Reserved address space; pages are committed as they are needed. A 32-bit
    // host has too little address space to reserve more for every actor.
    static constexpr size_t limit = sizeof(void *) == 4 ? size_t{1} << 20 : size_t{64} << 20;
    // The smallest actor takes up to 16 KiB, whole pages of the host included, and
    // 64 KiB more while its receives have room for any number of arrays.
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
    size_t fields_ = 0, untrimmed_ = 0;
    // Two rows: what the running turn sees, then the last committed values.
    Cell *live_ = nullptr, *committed_ = nullptr;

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
    // Less than an eighth of the process's limit is left.
    static bool scarce() { return total_ && total_->used() > total_->limit() - total_->limit() / 8; }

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

    // Text outside the fields, for the arrays of the state. A kept text is a
    // number that `kept_text` reads, 0 when it is empty. False when the heap is full.
    bool keep_text(std::string_view text, int64_t &kept) {
        Cell cell;
        if (!store(text, cell))
            return false;
        kept = static_cast<int64_t>(cell);
        return true;
    }
    std::string_view kept_text(int64_t kept) const { return view(static_cast<Cell>(kept)); }
    void free_text(int64_t kept) { release_text(static_cast<Cell>(kept)); }

    // Whether the turn changed any field.
    template <class IsText> bool commit(IsText is_text) { return settle(committed_, live_, is_text); }
    template <class IsText> void rollback(IsText is_text) { settle(live_, committed_, is_text); }

    // What counts against the limit of the process between two heaps.
    class Charge {
        size_t bytes_ = 0;

      public:
        Charge() = default;
        explicit Charge(size_t bytes) : bytes_(bytes) {}
        Charge(Charge &&other) noexcept : bytes_(std::exchange(other.bytes_, 0)) {}
        Charge &operator=(Charge &&other) noexcept {
            std::swap(bytes_, other.bytes_);
            return *this;
        }
        ~Charge() { keep(0); }
        size_t bytes() const { return bytes_; }
        // Gives the rest back.
        void keep(size_t bytes) {
            if (bytes >= bytes_)
                return;
            total_->refund(bytes_ - bytes);
            bytes_ = bytes;
        }
        void give(size_t bytes) { keep(bytes_ - (bytes < bytes_ ? bytes : bytes_)); }
        // False, with nothing added, at the limit.
        bool add(size_t bytes) {
            if (!total_)
                return true;
            if (!total_->charge(bytes))
                return false;
            bytes_ += bytes;
            return true;
        }
    };

    // Committed values outside any heap: of an incarnation that failed, or those
    // that an actor had before an upgrade.
    class Saved {
        friend class ActorMemory;
        struct Value {
            Cell cell = 0; // a number, or zero
            size_t bytes = 0;
            std::unique_ptr<char[]> text;
        };
        std::vector<Value> values_;
        size_t bytes_ = 0;

      public:
        Charge charge;
        size_t bytes() const { return bytes_; }
    };

    // Moves the committed values out. This memory stores nothing more, and its
    // charge goes with them. Each text leaves the heap before the next one is
    // copied, so only one of them exists twice at any time. False when the
    // process is out of memory.
    template <class IsText> bool take(IsText is_text, Saved &saved) {
        rollback(is_text);
        saved.charge = Charge(heap_.take_shared_charge());
        heap_.trim();
        saved.values_.resize(fields_);
        for (size_t i = 0; i < fields_; ++i) {
            auto &value = saved.values_[i];
            if (!is_text(i)) {
                value.cell = committed_[i];
                continue;
            }
            const auto text = view(committed_[i]);
            if (text.empty())
                continue;
            value.text.reset(new (std::nothrow) char[text.size()]);
            if (!value.text)
                return false;
            std::memcpy(value.text.get(), text.data(), text.size());
            saved.bytes_ += value.bytes = text.size();
            release_text(committed_[i]);
            live_[i] = committed_[i] = 0;
            freed(value.bytes);
        }
        return true;
    }
    // Copies the committed values. False when the process is out of memory or at
    // its limit, which the copies count against too.
    template <class IsText> bool copy(IsText is_text, Saved &saved) const {
        saved.values_.resize(fields_);
        for (size_t i = 0; i < fields_; ++i) {
            auto &value = saved.values_[i];
            if (!is_text(i)) {
                value.cell = committed_[i];
                continue;
            }
            const auto text = view(committed_[i]);
            if (text.empty())
                continue;
            value.text.reset(new (std::nothrow) char[text.size()]);
            if (!value.text || !saved.charge.add(text.size()))
                return false;
            std::memcpy(value.text.get(), text.data(), text.size());
            saved.bytes_ += value.bytes = text.size();
        }
        return true;
    }
    // After a block of this size was released: gives pages back to the system
    // from time to time.
    void freed(size_t bytes) {
        if ((untrimmed_ += bytes) < size_t{256} << 10)
            return;
        untrimmed_ = 0;
        heap_.trim();
    }

    // The next incarnation's memory. The old one has to be gone.
    static std::unique_ptr<ActorMemory> create(Saved &saved) {
        auto next = create(saved.values_.size());
        for (size_t i = 0; next && i < saved.values_.size(); ++i) {
            auto &value = saved.values_[i];
            next->live_[i] = value.cell;
            if (value.text) {
                saved.charge.give(value.bytes); // the copy counts from here on
                if (!next->store({value.text.get(), value.bytes}, next->live_[i]))
                    return nullptr;
                value.text.reset();
            }
            next->committed_[i] = next->live_[i];
        }
        return next;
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
    template <class IsText> bool settle(Cell *to, const Cell *from, IsText is_text) {
        bool changed = false;
        for (size_t i = 0; i < fields_; ++i) {
            if (to[i] == from[i])
                continue;
            changed = true;
            if (is_text(i))
                release_text(to[i]);
            to[i] = from[i];
        }
        return changed;
    }
};

} // namespace atto::runtime
