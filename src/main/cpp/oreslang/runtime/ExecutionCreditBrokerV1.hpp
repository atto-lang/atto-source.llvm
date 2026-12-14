#pragma once
// Trusted host prototype. Physical quiescence and CONTROL publication are
// established by the host, never by a guest. No scheduler wiring.
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
namespace atto::host {
enum class CreditLane : unsigned { Shared, Private, Untrusted, Control };
enum class CreditStatus { Ok, Busy, Denied };
template<std::uint64_t MaxEpoch = std::numeric_limits<std::uint64_t>::max()>
class ExecutionCreditBrokerV1 final {
    static_assert(MaxEpoch > 0);
    enum class Phase { Idle, Running, Cancelling };
    struct Slot { Phase phase = Phase::Idle; std::uint64_t epoch = 0; };
    struct Identity {};
public:
    class Lease final {
        friend class ExecutionCreditBrokerV1;
        const std::shared_ptr<const Identity> identity_;
        const CreditLane lane_;
        const std::uint64_t epoch_;
        Lease(std::shared_ptr<const Identity> id, CreditLane lane, std::uint64_t epoch)
            : identity_(std::move(id)), lane_(lane), epoch_(epoch) {}
    public:
        Lease(const Lease&) = default;
        Lease(Lease&&) = default;
        std::uint64_t epoch() const noexcept { return epoch_; }
    };
    struct Admission { CreditStatus status; std::optional<Lease> lease; };
    struct Snapshot { unsigned used; unsigned capacity; bool control_pending; };
    explicit ExecutionCreditBrokerV1(unsigned capacity) : capacity_(capacity) {
        if (capacity < 1 || capacity > 4) throw std::invalid_argument("credit capacity");
    }
    ExecutionCreditBrokerV1(const ExecutionCreditBrokerV1&) = delete;
    ExecutionCreditBrokerV1& operator=(const ExecutionCreditBrokerV1&) = delete;
    std::optional<Snapshot> snapshot() const {
        std::unique_lock<std::mutex> lock(gate_, std::try_to_lock);
        if (!lock) return std::nullopt;
        return Snapshot{used_, capacity_, pending_};
    }
    CreditStatus set_control_pending(bool pending) {
        std::unique_lock<std::mutex> lock(gate_, std::try_to_lock);
        if (!lock) return CreditStatus::Busy;
        pending_ = pending;
        return CreditStatus::Ok;
    }
    Admission try_acquire(CreditLane lane) {
        std::unique_lock<std::mutex> lock(gate_, std::try_to_lock);
        if (!lock) return {CreditStatus::Busy, std::nullopt};
        const auto i = static_cast<unsigned>(lane);
        if (i >= slots_.size()) return {CreditStatus::Denied, std::nullopt};
        auto& slot = slots_[i];
        if (slot.phase != Phase::Idle || used_ >= capacity_ ||
            (lane != CreditLane::Control && pending_ && capacity_ - used_ == 1) ||
            slot.epoch == MaxEpoch) return {CreditStatus::Denied, std::nullopt};
        Lease lease(identity_, lane, slot.epoch + 1);
        ++slot.epoch;
        slot.phase = Phase::Running;
        ++used_;
        return {CreditStatus::Ok, std::optional<Lease>(std::move(lease))};
    }
    CreditStatus cancel(const Lease& lease) {
        std::unique_lock<std::mutex> lock(gate_, std::try_to_lock);
        if (!lock) return CreditStatus::Busy;
        if (!authentic(lease)) return CreditStatus::Denied;
        auto& slot = slots_[static_cast<unsigned>(lease.lane_)];
        if (slot.phase != Phase::Running) return CreditStatus::Denied;
        slot.phase = Phase::Cancelling;
        return CreditStatus::Ok;
    }
    CreditStatus retire(const Lease& lease, bool physically_quiescent) {
        std::unique_lock<std::mutex> lock(gate_, std::try_to_lock);
        if (!lock) return CreditStatus::Busy;
        if (!physically_quiescent || !authentic(lease) || used_ == 0)
            return CreditStatus::Denied;
        slots_[static_cast<unsigned>(lease.lane_)].phase = Phase::Idle;
        --used_;
        return CreditStatus::Ok;
    }
private:
    bool authentic(const Lease& lease) const {
        const auto i = static_cast<unsigned>(lease.lane_);
        return lease.identity_ == identity_ && i < slots_.size() &&
            slots_[i].epoch == lease.epoch_ && slots_[i].phase != Phase::Idle;
    }
    const std::shared_ptr<const Identity> identity_ = std::make_shared<Identity>();
    const unsigned capacity_;
    mutable std::mutex gate_;
    std::array<Slot,4> slots_{};
    unsigned used_ = 0;
    bool pending_ = false;
};
} // namespace atto::host
