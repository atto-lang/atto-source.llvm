#pragma once

#include "oreslang/runtime/ActorSlabHeap.hpp"
#include "oreslang/runtime/OwnedSlabByteRange.hpp"
#include <cstring>
#include <memory>
#include <new>
#include <utility>

namespace oreslang::runtime {

// Trusted single-scheduler profile. Owns the underlying pool and each slab;
// never exposes the pool, heap or raw address. This is not a concurrent API.
// Session closure fences new pins. Existing pins can finish byte access.
// Last pin triggers real slab retirement before region recycling.
template<std::size_t PageBytes>
class BasicOwnedSlabRegionPool final {
    using Pool = BasicActorHeapRegionPool<PageBytes>;
    using Heap = BasicActorSlabHeap<PageBytes>;
    using RawHandle = typename Heap::ScopedHandle;
    template<class T> using Result = typename Heap::template Result<T>;

    struct State {
        std::shared_ptr<Pool> pool;
        typename Pool::Lease lease;
        std::unique_ptr<Heap> heap;
        std::size_t pins = 0, max_pins;
        bool closing = false, closed = false, recycled = false;
        // Failed initialization is conservatively quarantined unless known clean.
        bool recyclable = false;
        State(std::shared_ptr<Pool> p, std::size_t cap)
            : pool(std::move(p)), max_pins(cap) {}
        ~State() { close(); }
        void finish() noexcept {
            if (!closing || closed || pins != 0) return;
            if (heap) { heap->retire(); heap.reset(); }
            if (recyclable && lease) recycled = pool->release_scoped(lease);
            closed = true;
        }
        void close() noexcept { closing = true; finish(); }
        void unpin() noexcept { --pins; finish(); }
    };

    std::shared_ptr<Pool> pool_;
    std::size_t max_pins_;

public:
    class Session;
    class Pin;
    // A typed receipt binds the allocation's requested extent, not its
    // rounded slab capacity. A copy retains the same immutable bound.
    class ScopedHandle final {
        friend class Pin;
        RawHandle raw_{};
        std::size_t extent_ = 0;
        ScopedHandle(RawHandle raw, std::size_t extent) noexcept : raw_(raw), extent_(extent) {}
    public:
        ScopedHandle() noexcept = default;
        std::uint32_t word() const noexcept { return raw_.word(); }
    };
    class Pin final {
        friend class Session;
        std::shared_ptr<State> state_;
        explicit Pin(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
        Result<void*> address(const ScopedHandle& h, std::size_t offset,
                              std::size_t count) const noexcept {
            if (!state_ || !state_->heap) return {SlabStatus::Retired, nullptr};
            const auto ref = state_->heap->resolve_scoped_handle(h.raw_);
            if (!ref) return {ref.status, nullptr};
            std::size_t end = 0;
            if (!detail::owned_slab_range_end(h.extent_, offset, count, end))
                return {SlabStatus::InvalidSize, nullptr};
            // Even an empty operation must validate a live handle and range.
            return state_->heap->resolve(ref.value, end);
        }
    public:
        Pin() noexcept = default;
        Pin(const Pin&) = delete;
        Pin& operator=(const Pin&) = delete;
        Pin(Pin&&) noexcept = default;
        Pin& operator=(Pin&& other) noexcept {
            if (this != &other) { reset(); state_ = std::move(other.state_); }
            return *this;
        }
        ~Pin() { reset(); }
        explicit operator bool() const noexcept { return bool(state_); }
        void reset() noexcept {
            if (state_) { state_->unpin(); state_.reset(); }
        }
        Result<ScopedHandle> allocate(std::size_t bytes, std::size_t align = 8) noexcept {
            if (!state_ || state_->closing) return {SlabStatus::Retired, {}};
            const auto raw = state_->heap->allocate_scoped_handle(bytes, align);
            if (!raw) return {raw.status, {}};
            return {SlabStatus::Ok, ScopedHandle(raw.value, bytes)};
        }
        SlabStatus free(const ScopedHandle& h) noexcept {
            if (!state_ || state_->closing) return SlabStatus::Retired;
            return state_->heap->free_scoped_handle(h.raw_);
        }
        Result<std::uint8_t> read(const ScopedHandle& h, std::size_t index) const noexcept {
            const auto p = address(h, index, 1);
            if (!p) return {p.status, 0};
            return {SlabStatus::Ok, static_cast<const std::uint8_t*>(p.value)[index]};
        }
        SlabStatus write(const ScopedHandle& h, std::size_t index, std::uint8_t value) noexcept {
            const auto p = address(h, index, 1);
            if (!p) return p.status;
            static_cast<std::uint8_t*>(p.value)[index] = value;
            return SlabStatus::Ok;
        }

        // Trusted caller supplies a valid host buffer of at least count bytes.
        // No raw heap address escapes. No allocation or per-byte handle lookup.
        // Rejected operations do not modify either buffer.
        SlabStatus read_bytes(const ScopedHandle& h, std::size_t offset,
                              void* destination, std::size_t count) const noexcept {
            const auto p = address(h, offset, count);
            if (!p) return p.status;
            if (count == 0) return SlabStatus::Ok;
            if (!destination) return SlabStatus::InvalidRef;
            std::memmove(destination, static_cast<const std::byte*>(p.value) + offset, count);
            return SlabStatus::Ok;
        }
        SlabStatus write_bytes(const ScopedHandle& h, std::size_t offset,
                               const void* source, std::size_t count) noexcept {
            const auto p = address(h, offset, count);
            if (!p) return p.status;
            if (count == 0) return SlabStatus::Ok;
            if (!source) return SlabStatus::InvalidRef;
            std::memmove(static_cast<std::byte*>(p.value) + offset, source, count);
            return SlabStatus::Ok;
        }
    };

    class Session final {
        friend class BasicOwnedSlabRegionPool;
        std::shared_ptr<State> state_;
        explicit Session(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
    public:
        Session() noexcept = default;
        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;
        Session(Session&&) noexcept = default;
        Session& operator=(Session&& other) noexcept {
            if (this != &other) { close(); state_ = std::move(other.state_); }
            return *this;
        }
        ~Session() { close(); }
        explicit operator bool() const noexcept { return state_ && !state_->closing; }
        Pin pin() noexcept {
            if (!state_ || state_->closing || state_->pins == state_->max_pins) return {};
            ++state_->pins;
            return Pin(state_);
        }
        void close() noexcept { if (state_) state_->close(); }
        bool retired() const noexcept { return state_ && state_->closed; }
        bool recycled() const noexcept { return state_ && state_->recycled; }
    };

    BasicOwnedSlabRegionPool(std::uint32_t slots, std::size_t slot_bytes, std::size_t max_pins)
        : pool_(std::make_shared<Pool>(slots, slot_bytes, true)), max_pins_(max_pins) {}
    BasicOwnedSlabRegionPool(const BasicOwnedSlabRegionPool&) = delete;
    BasicOwnedSlabRegionPool& operator=(const BasicOwnedSlabRegionPool&) = delete;
    bool ok() const noexcept { return pool_->ok() && max_pins_ != 0; }
    std::uint32_t available() const noexcept { return pool_->available(); }

    Session open(std::uint32_t handle_capacity) {
        if (!ok() || !Heap::scoped_handle_capacity_fits(pool_->slot_bytes(), handle_capacity)) return {};
        // Single scheduler: a full pool can deny before allocating State.
        if (pool_->available() == 0) return {};
        auto state = std::make_shared<State>(pool_, max_pins_);
        state->lease = pool_->acquire_scoped();
        if (!state->lease) return {};
        void* buffer = pool_->resolve_scoped(state->lease);
        if (!buffer) return {};
        state->heap.reset(new (std::nothrow) Heap(buffer, pool_->slot_bytes(), handle_capacity));
        if (!state->heap) { state->recyclable = true; return {}; }
        if (!state->heap->ok()) return {};
        state->recyclable = true;
        return Session(std::move(state));
    }
};

using OwnedActorSlabRegionPool = BasicOwnedSlabRegionPool<4096>;
using OwnedActorSlabRegionPoolSmall = BasicOwnedSlabRegionPool<1024>;

} // namespace oreslang::runtime
