#pragma once
// Experimental trusted host adapter; NOT a guest ABI or hard-real-time path.
// Owns its slab exclusively. Never expose an Offset32 or a payload pointer.
#include "oreslang/runtime/ActorSlabHeap.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace oreslang::runtime {
class ActorSlabTemporalHeap final {
    enum class Phase { vacant, live, draining, quarantined };
    struct Slot {
        ActorSlabHeap::Handle32 word{};
        ActorSlabHeap::ScopedHandle scoped{};
        Phase phase = Phase::vacant;
        std::byte* data = nullptr;
        std::size_t extent = 0, readers = 0;
        bool writer = false;
    };
    static std::size_t checked_capacity(const ActorSlabHeapConfig& c, std::size_t budget) {
        if (!c.handle_capacity || c.handle_capacity > budget / sizeof(Slot))
            throw std::invalid_argument("temporal lease metadata budget");
        return c.handle_capacity;
    }
    struct State {
        std::mutex mutex;
        // Preallocate lease metadata before opening the exclusively owned slab.
        std::vector<Slot> slots;
        ActorSlabHeap slab;
        bool open, poisoned = false;
        State(const ActorSlabHeapConfig& c, std::size_t budget)
            : slots(checked_capacity(c, budget)), slab(c), open(slab.ok()) {}
        std::optional<std::size_t> index(ActorSlabHeap::Handle32 word) const noexcept {
            const auto bits = slab.handle_slot_bits();
            if (!bits || bits >= 32) return {};
            const auto one = word.word & ((std::uint32_t{1} << bits) - 1);
            if (!one || one > slots.size()) return {};
            return one - 1;
        }
        // All state changes linearize under mutex. Payload accesses use leases.
        void reclaim(Slot& s) noexcept {
            if (s.phase != Phase::draining || s.readers || s.writer) std::terminate();
            if (slab.free_handle(s.word) != SlabStatus::Ok) {
            if (slab.free_scoped_handle(s.scoped) != SlabStatus::Ok) {
                s.phase = Phase::quarantined;
                poisoned = true; open = false;
            } else s = Slot{};
        }
        void finish_if_quiescent() noexcept {
            if (open) return;
            for (const auto& s : slots)
                if (s.phase == Phase::live || s.phase == Phase::draining) return;
            slab.retire();
        }
        void stop() noexcept {
            open = false;
            for (auto& s : slots) {
                if (s.phase == Phase::live) s.phase = Phase::draining;
                if (s.phase == Phase::draining && !s.readers && !s.writer) reclaim(s);
            }
            finish_if_quiescent();
        }
    };
public:
    enum class Mode { read, write };
    class Handle final {
        friend class ActorSlabTemporalHeap;
        std::weak_ptr<State> issuer_;
        ActorSlabHeap::Handle32 word_{};
        Handle(const std::shared_ptr<State>& issuer, ActorSlabHeap::Handle32 word)
            : issuer_(issuer), word_(word) {}
    public:
        Handle() = default;
        // Host provenance wrapper. Neither the weak pointer nor this wrapper
        // is a guest Ref32. No raw-word import/export API.
    };
    class Lease final {
        friend class ActorSlabTemporalHeap;
        std::shared_ptr<State> state_;
        std::size_t index_ = 0;
        ActorSlabHeap::Handle32 word_{};
        std::byte* data_ = nullptr;
        std::size_t extent_ = 0;
        Mode mode_ = Mode::read;
        Lease(std::shared_ptr<State> state, std::size_t i, const Slot& s, Mode mode) noexcept
            : state_(std::move(state)), index_(i), word_(s.word), data_(s.data),
              extent_(s.extent), mode_(mode) {}
        void move_from(Lease&& other) noexcept {
            state_ = std::move(other.state_); index_ = other.index_; word_ = other.word_;
            data_ = std::exchange(other.data_, nullptr);
            extent_ = std::exchange(other.extent_, 0); mode_ = other.mode_;
        }
        bool range(std::size_t offset, std::size_t count) const noexcept {
            return state_ && offset <= extent_ && count <= extent_ - offset;
        }
    public:
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept { move_from(std::move(other)); }
        Lease& operator=(Lease&& other) noexcept {
            if (this != &other) { reset(); move_from(std::move(other)); }
            return *this;
        }
        ~Lease() { reset(); }
        // Lease objects are thread-confined; transfer requires synchronization.
        bool read(std::size_t offset, std::span<std::byte> out) const noexcept {
            if (!range(offset, out.size())) return false;
            if (!out.empty()) std::memcpy(out.data(), data_ + offset, out.size());
            return true;
        }
        bool write(std::size_t offset, std::span<const std::byte> in) noexcept {
            if (mode_ != Mode::write || !range(offset, in.size())) return false;
            if (!in.empty()) std::memcpy(data_ + offset, in.data(), in.size());
            return true;
        }
        void reset() noexcept {
            if (!state_) return;
            auto state = std::move(state_);
            data_ = nullptr; extent_ = 0;
            std::lock_guard guard(state->mutex);
            auto& s = state->slots[index_];
            if (!(s.word == word_) ||
                (s.phase != Phase::live && s.phase != Phase::draining)) std::terminate();
            if (mode_ == Mode::write) {
                if (!s.writer || s.readers) std::terminate();
                s.writer = false;
            } else {
                if (!s.readers || s.writer) std::terminate();
                --s.readers;
            }
            if (s.phase == Phase::draining && !s.readers && !s.writer) state->reclaim(s);
            if (state->poisoned) state->stop(); else state->finish_if_quiescent();
        }
    };
private:
    // The lease is owned by this private cell, never by a callback or view.
    // The gate serializes view operations against revocation, including copies
    // retained by another host thread. No callback executes under this gate.
    struct LexicalScope final {
        std::mutex gate;
        std::optional<Lease> lease;
        explicit LexicalScope(Lease&& l) : lease(std::move(l)) {}
        void close() noexcept {
            std::lock_guard guard(gate);
            lease.reset();
        }
    };
public:
    class LoanView final {
        friend class ActorSlabTemporalHeap;
        std::shared_ptr<LexicalScope> scope_;
        explicit LoanView(std::shared_ptr<LexicalScope> s) : scope_(std::move(s)) {}
    public:
        LoanView(const LoanView&) = default;
        LoanView& operator=(const LoanView&) = default;
        LoanView(LoanView&&) noexcept = default;
        LoanView& operator=(LoanView&&) noexcept = default;
        bool read(std::size_t offset, std::span<std::byte> out) const {
            if (!scope_) return false;
            std::lock_guard guard(scope_->gate);
            return scope_->lease && scope_->lease->read(offset,out);
        }
        bool write(std::size_t offset, std::span<const std::byte> in) const {
            if (!scope_) return false;
            std::lock_guard guard(scope_->gate);
            return scope_->lease && scope_->lease->write(offset,in);
        }
    };
    // Synchronous trusted host callback. false means admission denied, and
    // the callback was never invoked. Callback exceptions propagate unchanged.
    // Escaped views retain only a revoked cell after return/unwind.
    template<class Body>
    bool with_loan(const Handle& h, Mode mode, Body&& body) {
        auto loan = acquire(h,mode);
        if (!loan) return false;
        auto scope = std::make_shared<LexicalScope>(std::move(*loan));
        struct Guard {
            std::shared_ptr<LexicalScope> scope;
            ~Guard() { scope->close(); }
        } guard{scope};
        std::forward<Body>(body)(LoanView(scope));
        return true;
    }
    struct Stats {
        bool open, poisoned;
        std::size_t live, draining, quarantined, slab_live, sidecar_bytes;
    };
private:
    const std::shared_ptr<State> state_;
    std::optional<std::size_t> live_index(const Handle& h) const noexcept {
        // Caller holds mutex. Control identity survives address reuse.
        auto issuer = h.issuer_.lock();
        if (issuer.get() != state_.get()) return {};
        auto i = state_->index(h.word_);
        if (!i) return {};
        const auto& s = state_->slots[*i];
        if (s.phase != Phase::live || !(s.word == h.word_)) return {};
        return i;
    }
public:
    explicit ActorSlabTemporalHeap(const ActorSlabHeapConfig& c, std::size_t sidecar_budget)
        : state_(std::make_shared<State>(c, sidecar_budget)) {}
    ActorSlabTemporalHeap(const ActorSlabTemporalHeap&) = delete;
    ActorSlabTemporalHeap& operator=(const ActorSlabTemporalHeap&) = delete;
    ~ActorSlabTemporalHeap() { stop(); }
    std::optional<Handle> allocate(std::size_t bytes, std::size_t align = 8) {
        std::lock_guard guard(state_->mutex);
        if (!state_->open) return {};
        auto h = state_->slab.allocate_handle(bytes, align);
        if (!h) return {};
        auto i = state_->index(h.value);
        auto ref = state_->slab.resolve_handle(h.value);
        return allocate_locked(bytes, align, {});
    }
    // Trusted host byte source; exclusive caller access, no typed move/drop.
    template<std::size_t N>
    std::optional<Handle> promote_bytes(std::optional<std::array<std::byte,N>>& source) {
        std::lock_guard guard(state_->mutex);
        if (!source || N == 0) return {};
        auto h = allocate_locked(N, 8, std::span<const std::byte>(*source));
        if (h) source.reset();
        return h;
    }
private:
    // Caller holds mutex; publish metadata only after the byte copy.
    std::optional<Handle> allocate_locked(std::size_t bytes, std::size_t align, std::span<const std::byte> input) {
        if (!state_->open) return {};
        auto h = state_->slab.allocate_scoped_handle(bytes, align);
        if (!h) return {};
        const ActorSlabHeap::Handle32 word{h.value.word()};
        auto i = state_->index(word);
        auto ref = state_->slab.resolve_scoped_handle(h.value);
        auto p = ref ? state_->slab.resolve(ref.value, bytes)
                     : ActorSlabHeap::Result<void*>{SlabStatus::InvalidRef, nullptr};
        if (!i || state_->slots[*i].phase != Phase::vacant || !p || !p.value) {
            // Contradictory allocator result: fail closed; do not free a
            // potentially aliased live slot. Retire only after all leases.
            state_->poisoned = true; state_->stop(); return {};
        }
        auto& s = state_->slots[*i];
        s.word = h.value; s.phase = Phase::live;
        s.data = static_cast<std::byte*>(p.value); s.extent = bytes;
        return Handle(state_, h.value);
    }
        if (!input.empty()) std::memcpy(p.value, input.data(), input.size());
        s.word = word; s.scoped = h.value; s.phase = Phase::live;
        s.data = static_cast<std::byte*>(p.value); s.extent = bytes;
        return Handle(state_, word);
    }
public:
    std::optional<Lease> acquire(const Handle& h, Mode mode) {
        std::lock_guard guard(state_->mutex);
        if (!state_->open || (mode != Mode::read && mode != Mode::write)) return {};
        auto i = live_index(h);
        if (!i) return {};
        auto& s = state_->slots[*i];
        if (s.writer || (mode == Mode::write && s.readers)) return {};
        if (mode == Mode::write) s.writer = true;
        else {
            if (s.readers == std::numeric_limits<std::size_t>::max()) return {};
            ++s.readers;
        }
        return Lease(state_, *i, s, mode);
    }
    // Trusted owner operation; handle possession alone grants no guest destroy authority.
    bool destroy(const Handle& h) {
        std::lock_guard guard(state_->mutex);
        if (!state_->open) return false;
        auto i = live_index(h);
        if (!i) return false;
        auto& s = state_->slots[*i];
        s.phase = Phase::draining;
        if (!s.readers && !s.writer) state_->reclaim(s);
        if (state_->poisoned) state_->stop();
        return true;
    }
    void stop() noexcept { std::lock_guard guard(state_->mutex); state_->stop(); }
    // Host-only coherent snapshot of a single owned slab. The slab's live
    // block bytes include draining allocations until the final lease reclaims
    // them. Requested extents are not rounded allocator block charges.
    enum class MemoryPhase { open, draining, retired, poisoned };
    struct MemorySnapshotV1 {
        MemoryPhase phase;
        std::optional<SlabMemoryPressureV1> pressure;
        std::size_t live_slots, draining_slots;
    };
    MemorySnapshotV1 memory_snapshot_v1() const {
        std::lock_guard guard(state_->mutex);
        if (state_->poisoned)
            return {MemoryPhase::poisoned, std::nullopt, 0, 0};
        if (!state_->slab.ok())
            return {MemoryPhase::retired, std::nullopt, 0, 0};
        std::size_t live = 0, draining = 0;
        for (const auto& s : state_->slots) {
            live += s.phase == Phase::live;
            draining += s.phase == Phase::draining;
        }
        auto pressure = state_->slab.slab_memory_pressure_v1();
        // Both populations are disjoint subsets of the fixed slot vector.
        if (!pressure || pressure->live_objects != live + draining
                || (!state_->open && live != 0))
            return {MemoryPhase::poisoned, std::nullopt, 0, 0};
        return {state_->open ? MemoryPhase::open : MemoryPhase::draining,
                pressure, live, draining};
    }
    Stats stats() const {
        std::lock_guard guard(state_->mutex);
        Stats out{state_->open, state_->poisoned, 0, 0, 0,
                  state_->slab.stats().live_objects, state_->slots.size() * sizeof(Slot)};
        for (const auto& s : state_->slots) {
            out.live += s.phase == Phase::live;
            out.draining += s.phase == Phase::draining;
            out.quarantined += s.phase == Phase::quarantined;
        }
        return out;
    }
};
} // namespace oreslang::runtime
