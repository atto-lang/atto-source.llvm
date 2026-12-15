#pragma once
#include "oreslang/runtime/NativeReadyPolicy.hpp"
#include "oreslang/runtime/NativeSelectableI64Channel.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <thread>

namespace oreslang::runtime {

// Trusted owner-thread immediate combination. Channels outlive the probe.
// Each activation owns one policy, regardless of the number of endpoints.
// No retained waiter, suspend, cross-owner cancellation, or guest lowering.
template <std::size_t N, std::size_t History, std::size_t Capacity,
          std::size_t MaxWaiters = 64>
class NativePolicyCombinationProbe final {
    static_assert(N >= 2 && N <= 64);
    using Channel = NativeSelectableI64Channel<Capacity, MaxWaiters>;
    using I = std::int64_t;
public:
    using Result = typename Channel::template CombinationReadResult<N>;
    struct Outcome { Result result; I next_tick = -1; };
private:
    const std::thread::id owner_ = std::this_thread::get_id();
    const std::array<Channel*, N> channels_;
    const std::size_t quorum_;
    oreslang::NativeReadyPolicy<History> policy_;
    I last_ = -1;
    bool busy_ = false;
    struct BusyScope {
        bool& flag;
        explicit BusyScope(bool& f) : flag(f) { flag = true; }
        ~BusyScope() { flag = false; }
    };
public:
    NativePolicyCombinationProbe(const std::array<Channel*, N>& channels,
            std::size_t quorum, oreslang::ReadyPolicyConfig config)
        : channels_(channels), quorum_(quorum), policy_(config) {
        if (!quorum || quorum > N || policy_.probe(0) == oreslang::ReadyDecision::invalid)
            throw std::invalid_argument("invalid combination descriptor");
        for (std::size_t i = 0; i < N; ++i) {
            if (!channels_[i]) throw std::invalid_argument("null read channel");
            for (std::size_t j = 0; j < i; ++j)
                if (channels_[i] == channels_[j])
                    throw std::invalid_argument("aliased combination channel");
        }
    }
    NativePolicyCombinationProbe(const NativePolicyCombinationProbe&) = delete;
    NativePolicyCombinationProbe& operator=(const NativePolicyCombinationProbe&) = delete;

    Outcome try_read(I now) {
        if (std::this_thread::get_id() != owner_ || busy_)
            throw std::logic_error("combination requires serialized owner");
        if (now < 0 || now < last_) throw std::invalid_argument("invalid policy clock");
        BusyScope guard(busy_);
        last_ = now;
        const auto d = policy_.next_eligible(now);
        using D = oreslang::ReadyDeadlineKind;
        if (d.kind == D::invalid || d.kind == D::out_of_range)
            throw std::invalid_argument("invalid policy deadline");
        if (d.kind == D::exhausted) {
            Result result;
            result.status = Channel::CombinationStatus::Exhausted;
            return {result, -1};
        }
        if (d.kind == D::future) return {Result{}, d.tick};
        std::array<typename Channel::NotificationBatch, N> notifications;
        auto result = Channel::try_read_combination_deferred(channels_, quorum_, notifications);
        if (result.status != Channel::CombinationStatus::Value) return {result, -1};
        // No other owner can observe private policy state. No external
        // callback has run. The charge at this snapshot cannot fail.
        if (!policy_.try_commit(now, true)) std::terminate();
        for (std::size_t k = 0; k < result.count; ++k) notifications[k].dispatch();
        return {result, -1};
    }
};

} // namespace oreslang::runtime
