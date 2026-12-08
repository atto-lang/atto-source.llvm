#pragma once
#include <atomic>
#include <memory>

namespace oreslang::dop::mir {
// Trusted host signal only. It grants no registry, pointer or release authority.
// A handle can outlive the scope, but cannot cancel a replacement scope.
class OwnerScopeSignalV1 final {
    enum class Phase : unsigned { Active, Cancelled, Exited };
    using State = std::atomic<Phase>;
    const std::shared_ptr<State> state_{std::make_shared<State>(Phase::Active)};
public:
    class Handle final {
        friend class OwnerScopeSignalV1;
        const std::weak_ptr<State> state_;
        explicit Handle(const std::shared_ptr<State>& state) noexcept : state_(state) {}
    public:
        bool cancel() const noexcept {
            const auto state = state_.lock();
            if (!state) return false;
            auto expected = Phase::Active;
            return state->compare_exchange_strong(expected, Phase::Cancelled,
                std::memory_order_seq_cst);
        }
    };
    OwnerScopeSignalV1() = default;
    OwnerScopeSignalV1(const OwnerScopeSignalV1&) = delete;
    OwnerScopeSignalV1& operator=(const OwnerScopeSignalV1&) = delete;
    OwnerScopeSignalV1(OwnerScopeSignalV1&&) = delete;
    OwnerScopeSignalV1& operator=(OwnerScopeSignalV1&&) = delete;
    ~OwnerScopeSignalV1() { finish(); }
    Handle handle() const noexcept { return Handle(state_); }
    bool admits() const noexcept {
        return state_->load(std::memory_order_seq_cst) == Phase::Active;
    }
    void finish() noexcept { state_->store(Phase::Exited, std::memory_order_seq_cst); }
};
} // namespace oreslang::dop::mir
