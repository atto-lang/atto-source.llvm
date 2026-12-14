#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

// Candidate runtime substrate. T must be a self-contained value; trivial copy
// alone cannot certify that embedded pointers are nonescaping or immutable.
// Fixed slots; runtime must own slot allocation and object lifetime. SC baseline.
namespace oreslang {
template<class T, std::size_t N> class LeftRightSnapshotV1 final {
    static_assert(N > 0);
    static_assert(std::is_trivially_copyable_v<T> &&
                  std::is_nothrow_copy_constructible_v<T> &&
                  std::is_nothrow_copy_assignable_v<T>);
    struct alignas(64) Slot { std::atomic<std::uint64_t> ticket{0}; };
    std::array<Slot,N> slots_{};
    std::array<T,2> replicas_;
    std::atomic<unsigned> active_{0};
    std::atomic_flag writer_ = ATOMIC_FLAG_INIT;
    bool pending_ = false, watching_ = false;
    unsigned old_ = 0;
    std::size_t cursor_ = 0;
    std::uint64_t observed_ = 0;
    struct Unlock { std::atomic_flag& flag; ~Unlock() { flag.clear(); } };
public:
    enum class Publish { published, repair_pending, busy };
    enum class Step { idle, waiting, repaired, busy };
    enum class BudgetStep { idle, waiting, pending, repaired, busy };
    enum class ReadStatus { read, invalid_slot, busy, exhausted };
    explicit LeftRightSnapshotV1(const T& initial) noexcept : replicas_{initial,initial} {}
    LeftRightSnapshotV1(const LeftRightSnapshotV1&) = delete;
    LeftRightSnapshotV1& operator=(const LeftRightSnapshotV1&) = delete;
    std::optional<T> try_read(std::size_t id) noexcept {
        ReadStatus status;
        return try_read_detailed(id,status);
    }
    // Status belongs to this invocation; callers must not share its storage
    // concurrently. No denial retires another reader or changes its ticket.
    std::optional<T> try_read_detailed(std::size_t id, ReadStatus& status) noexcept {
        if (id >= N) { status=ReadStatus::invalid_slot; return std::nullopt; }
        auto& ticket = slots_[id].ticket;
        auto t = ticket.load();
        if (t & 1U) { status=ReadStatus::busy; return std::nullopt; }
        if (t >= std::numeric_limits<std::uint64_t>::max()-1) {
            status=ReadStatus::exhausted; return std::nullopt;
        }
        if (!ticket.compare_exchange_strong(t,t+1)) {
            status=ReadStatus::busy; return std::nullopt;
        }
        T value = replicas_[active_.load()];
        ticket.store(t+2);
        status=ReadStatus::read;
        return value;
    }
    // Full snapshot replacement, not callback replay; caller computes value.
    // A successful publication is irrevocable; repair may be helped by another
    // trusted carrier, but new publications must wait until repair completes.
    Publish try_publish(const T& value) noexcept {
        if (writer_.test_and_set()) return Publish::busy;
        Unlock unlock{writer_};
        if (pending_) return Publish::repair_pending;
        old_ = active_.load();
        replicas_[1U-old_] = value;
        cursor_ = 0; watching_ = false; pending_ = true;
        active_.store(1U-old_);
        return Publish::published;
    }
    Step try_step() noexcept {
        switch (try_step_budgeted(N)) {
            case BudgetStep::idle: return Step::idle;
            case BudgetStep::waiting: return Step::waiting;
            case BudgetStep::repaired: return Step::repaired;
            case BudgetStep::busy: return Step::busy;
            case BudgetStep::pending: return Step::waiting; // unreachable with N
        }
        return Step::waiting;
    }
    // At most max_slots observations and one fixed-size replica copy.
    // A zero budget performs no scan or copy. Not a wall-clock bound.
    BudgetStep try_step_budgeted(std::size_t max_slots) noexcept {
        if (writer_.test_and_set()) return BudgetStep::busy;
        Unlock unlock{writer_};
        if (!pending_) return BudgetStep::idle;
        if (!max_slots) return BudgetStep::pending;
        std::size_t scanned = 0;
        while (cursor_ < N && scanned < max_slots) {
            ++scanned;
            if (!watching_) { observed_ = slots_[cursor_].ticket.load(); watching_ = true; }
            if ((observed_ & 1U) && slots_[cursor_].ticket.load() == observed_) return BudgetStep::waiting;
            ++cursor_; watching_ = false;
        }
        if (cursor_ < N) return BudgetStep::pending;
        // The active replica is immutable during repair, so full copy is safe.
        replicas_[old_] = replicas_[1U-old_];
        pending_ = false;
        return BudgetStep::repaired;
    }
};
} // namespace oreslang
