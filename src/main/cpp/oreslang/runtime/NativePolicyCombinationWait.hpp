#pragma once
#include "oreslang/runtime/NativePolicyCombinationProbe.hpp"
#include <atomic>
#include <memory>
#include <optional>

namespace oreslang::runtime {

// Trusted owner-pumped wait. No producer callback retains the wait, channel
// pointer, actor or executable continuation. A receipt is advisory only.
// Callers keep the channels alive and serialize destruction with owner calls.
template <std::size_t N, std::size_t History, std::size_t Capacity,
          std::size_t MaxWaiters = 64>
class NativePolicyCombinationWait final {
    using Channel = NativeSelectableI64Channel<Capacity, MaxWaiters>;
    using Probe = NativePolicyCombinationProbe<N, History, Capacity, MaxWaiters>;
    using I = std::int64_t;
    struct State {
        std::atomic<bool> dirty{true};
        std::atomic<bool> retired{false};
    };
public:
    class Receipt {
        std::shared_ptr<State> state_;
        friend class NativePolicyCombinationWait;
        explicit Receipt(std::shared_ptr<State> s) : state_(std::move(s)) {}
    public:
        bool ready() const noexcept {
            return state_->retired.load(std::memory_order_acquire) ||
                   state_->dirty.load(std::memory_order_acquire);
        }
        bool retired() const noexcept {
            return state_->retired.load(std::memory_order_acquire);
        }
    };
    struct Step {
        typename Probe::Outcome outcome;
        std::optional<Receipt> readiness;
    };
private:
    const std::array<Channel*, N> channels_;
    Probe probe_;
    std::atomic<bool> busy_{false};
    bool closed_ = false;
    std::shared_ptr<State> round_;
    std::array<typename Channel::Subscription, N> arms_{};
    struct Gate {
        std::atomic<bool>& flag;
        explicit Gate(std::atomic<bool>& f) : flag(f) {
            if (flag.exchange(true, std::memory_order_acquire))
                throw std::logic_error("combination wait requires serialized owner");
        }
        ~Gate() { flag.store(false, std::memory_order_release); }
    };
    void retire() {
        if (!round_) return;
        round_->retired.store(true, std::memory_order_release);
        for (auto& arm : arms_) {
            (void)arm.close();
            arm = {};
        }
        round_.reset();
    }
    void attach() {
        round_ = std::make_shared<State>();
        try {
            for (std::size_t i=0;i<N;++i) {
                auto state = round_;
                arms_[i] = channels_[i]->subscribe_readable_advisory(
                    [state](const auto&) noexcept {
                        // Late deliveries touch only the old receipt, never a new round.
                        state->dirty.store(true, std::memory_order_release);
                    });
            }
        } catch (...) {
            retire();
            throw;
        }
    }
public:
    NativePolicyCombinationWait(const std::array<Channel*, N>& channels,
            std::size_t quorum, oreslang::ReadyPolicyConfig config)
        : channels_(channels), probe_(channels, quorum, config, true) {}
    NativePolicyCombinationWait(const NativePolicyCombinationWait&) = delete;
    NativePolicyCombinationWait& operator=(const NativePolicyCombinationWait&) = delete;
    ~NativePolicyCombinationWait() { retire(); }

    Step pump(I now) {
        Gate gate(busy_);
        if (closed_) throw std::logic_error("combination wait closed");
        // Try immediate admission before retaining any waiter.
        if (!round_) {
            auto first = probe_.try_read(now);
            if (first.result.status != Channel::CombinationStatus::Miss || first.next_tick >= 0)
                return {first, std::nullopt};
            attach();
        }
        // Clear BEFORE scanning. Each subsequent producer notification
        // survives this scan; initial attach callbacks need no special case.
        round_->dirty.exchange(false, std::memory_order_acq_rel);
        try {
            auto outcome = probe_.try_read(now);
            if (outcome.result.status != Channel::CombinationStatus::Miss || outcome.next_tick >= 0) {
                retire();
                return {outcome, std::nullopt};
            }
            return {outcome, Receipt(round_)};
        } catch (...) {
            retire();
            throw;
        }
    }
    void close() {
        Gate gate(busy_);
        closed_ = true;
        retire();
    }
};
} // namespace oreslang::runtime
