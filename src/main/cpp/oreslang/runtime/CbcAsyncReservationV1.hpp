#pragma once
#include "MultiPoolReservationLedgerV1.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
namespace atto_cbc_v1 {
// Trusted provider adapter candidate. Admit before submitting operations.
// A completion bit is acknowledged ONLY after its provider relinquishes all
// backing ownership (or proves submission never acquired it). Cancellation is
// intent, not completion. Ledger and registry must outlive all provider calls.
// A live registry cannot be destroyed; callers must drain it first.
// Lock order: registry -> ledger. No provider callbacks under either lock.
template<std::size_t Pools, std::size_t LedgerSlots, std::size_t Slots>
class AsyncReservation final {
    static_assert(Slots > 0);
    using L = atto_multi_pool_v1::Ledger<Pools, LedgerSlots>;
    static constexpr auto limit = std::numeric_limits<std::uint64_t>::max();
    inline static std::atomic<std::uint64_t> next_id_{1};
    static std::uint64_t allocate_id() noexcept {
        auto n = next_id_.load(std::memory_order_relaxed);
        while (n != limit)
            if (next_id_.compare_exchange_weak(n,n+1,std::memory_order_relaxed)) return n;
        return 0;
    }
public:
    class Handle final {
        friend class AsyncReservation;
        std::uint64_t id_, generation_;
        std::size_t slot_;
        Handle(std::uint64_t id,std::uint64_t gen,std::size_t s) noexcept
            : id_(id),generation_(gen),slot_(s) {}
    };
    enum class Completion { rejected, pending, retired };
    struct Status { bool closed; std::size_t active; };
    using Clock = std::chrono::steady_clock;
    enum class DrainWait { not_closed, drained, deadline_expired };
private:
    struct Entry {
        std::optional<typename L::Receipt> receipt;
        std::uint64_t generation=1, pending=0;
        bool cancelled=false;
    };
    L& ledger_;
    const std::uint64_t id_=allocate_id();
    std::mutex gate_;
    std::condition_variable changed_;
    std::array<Entry,Slots> entries_{};
    bool closed_=false;
    bool drained_locked() const noexcept {
        for (const auto& e:entries_) if (e.receipt) return false;
        return true;
    }
    Entry* lookup(const Handle& h) noexcept {
        if (!id_ || h.id_!=id_ || h.slot_>=Slots) return nullptr;
        auto& e=entries_[h.slot_];
        return e.receipt && e.generation==h.generation_ ? &e : nullptr;
    }
public:
    explicit AsyncReservation(L& ledger) noexcept : ledger_(ledger) {}
    AsyncReservation(const AsyncReservation&)=delete;
    AsyncReservation& operator=(const AsyncReservation&)=delete;
    ~AsyncReservation() noexcept {
        // External lifetime synchronization is required, including completions.
        for (auto& e:entries_) if (e.receipt) std::terminate();
    }
    [[nodiscard]] std::optional<Handle> admit(const typename L::Request& request,
                                               std::uint64_t operations) {
        std::lock_guard lock(gate_);
        if (!id_ || closed_ || !operations) return std::nullopt;
        for (std::size_t i=0;i<Slots;++i) {
            auto& e=entries_[i];
            if (e.receipt || e.generation==limit) continue;
            auto r=ledger_.reserve(request);
            if (!r) return std::nullopt;
            e.receipt.emplace(std::move(*r));
            e.pending=operations; e.cancelled=false;
            return Handle(id_,e.generation,i);
        }
        return std::nullopt;
    }
    [[nodiscard]] bool request_cancel(const Handle& h) {
        std::lock_guard lock(gate_);
        auto e=lookup(h);
        if (!e || e->cancelled) return false;
        e->cancelled=true; return true;
    }
    [[nodiscard]] bool close_admission() {
        std::lock_guard lock(gate_);
        return !std::exchange(closed_,true);
    }
    [[nodiscard]] Status status() {
        std::lock_guard lock(gate_);
        Status s{closed_,0};
        for (auto& e:entries_) if (e.receipt) ++s.active;
        return s;
    }
    // Observation only; never runs provider code or cancels pending operations.
    // External lifetime synchronization includes all waiters.
    [[nodiscard]] DrainWait wait_until_drained(Clock::time_point deadline) {
        std::unique_lock lock(gate_);
        if (!closed_) return DrainWait::not_closed;
        return changed_.wait_until(lock,deadline,[this]{return drained_locked();})
            ? DrainWait::drained : DrainWait::deadline_expired;
    }
    [[nodiscard]] Completion confirm_relinquished(const Handle& h,std::uint64_t bit) {
        std::lock_guard lock(gate_);
        auto e=lookup(h);
        if (!e || !bit || (bit&(bit-1)) || !(e->pending&bit)) return Completion::rejected;
        e->pending &= ~bit;
        if (e->pending) return Completion::pending;
        if (!ledger_.acknowledge_reclaim(*e->receipt)) std::terminate();
        e->receipt.reset(); e->cancelled=false; ++e->generation;
        changed_.notify_all();
        return Completion::retired;
    }
};
}
