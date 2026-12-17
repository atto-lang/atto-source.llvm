#pragma once
#include "oreslang/runtime/NativeReadyPolicy.hpp"
#include "oreslang/runtime/NativeSelectableI64Channel.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <thread>

namespace oreslang::runtime {

// Trusted immediate combination. Channels outlive the probe.
// Default thread affinity; internal opt-in permits serialized carrier migration.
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
    const std::thread::id owner_;
    const std::array<Channel*, N> channels_;
    const std::size_t quorum_;
    oreslang::NativeReadyPolicy<History> policy_;
    I last_ = -1;
    std::atomic<bool> busy_{false};
    struct BusyScope {
        std::atomic<bool>& flag;
        explicit BusyScope(std::atomic<bool>& f) : flag(f) {
            if (flag.exchange(true, std::memory_order_acquire))
                throw std::logic_error("combination requires serialized owner");
        }
        ~BusyScope() { flag.store(false, std::memory_order_release); }
    };
public:
    NativePolicyCombinationProbe(const std::array<Channel*, N>& channels,
            std::size_t quorum, oreslang::ReadyPolicyConfig config,
            bool serialized_carrier_migration = false)
        : owner_(serialized_carrier_migration ? std::thread::id{} : std::this_thread::get_id()),
          channels_(channels), quorum_(quorum), policy_(config) {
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
        if (owner_ != std::thread::id{} && std::this_thread::get_id() != owner_)
            throw std::logic_error("combination requires serialized owner");
        BusyScope guard(busy_);
        if (now < 0 || now < last_) throw std::invalid_argument("invalid policy clock");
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
