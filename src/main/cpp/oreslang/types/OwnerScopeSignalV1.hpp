#pragma once
#include <atomic>
#include <memory>
#include <stdexcept>

namespace oreslang::dop::mir {
// Lexical host signal chain. No memory or release authority is transferred.
class OwnerScopeSignalV1 final {
    enum class Phase : unsigned { Active, Cancelled, Exited };
    struct State {
        std::atomic<Phase> phase{Phase::Active};
        const std::shared_ptr<const State> parent;
        const unsigned depth;
        explicit State(std::shared_ptr<const State> p)
            : parent(p), depth(p ? p->depth + 1 : 1) {}
    };
    const std::shared_ptr<State> state_;
    static std::shared_ptr<State> create(const OwnerScopeSignalV1* parent) {
        if (parent && (!parent->admits() || parent->state_->depth >= 64))
            throw std::logic_error("inactive or excessively nested owner scope");
        return std::make_shared<State>(parent ? parent->state_ : nullptr);
    }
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
            return state->phase.compare_exchange_strong(expected, Phase::Cancelled,
                std::memory_order_seq_cst);
        }
    };
    explicit OwnerScopeSignalV1(const OwnerScopeSignalV1* parent = nullptr)
        : state_(create(parent)) {}
    OwnerScopeSignalV1(const OwnerScopeSignalV1&) = delete;
    OwnerScopeSignalV1& operator=(const OwnerScopeSignalV1&) = delete;
    OwnerScopeSignalV1(OwnerScopeSignalV1&&) = delete;
    OwnerScopeSignalV1& operator=(OwnerScopeSignalV1&&) = delete;
    ~OwnerScopeSignalV1() { finish(); }
    Handle handle() const noexcept { return Handle(state_); }
    bool admits() const noexcept {
        // All phases are monotone. If every load sees Active, they were
        // all Active at the first load. No allocation or recursion here.
        for (const auto* p = state_.get(); p;) {
            if (p->phase.load(std::memory_order_seq_cst) != Phase::Active) return false;
            // State ancestry is immutable and retained by the child.
            p = p->parent.get();
        }
        return true;
    }
    void finish() noexcept { state_->phase.store(Phase::Exited, std::memory_order_seq_cst); }
};
} // namespace oreslang::dop::mir
