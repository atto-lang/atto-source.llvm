#pragma once
#include "oreslang/runtime/NativeReadyPolicy.hpp"
#include "oreslang/runtime/NativeSelectableI64Channel.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <thread>

namespace oreslang::runtime {

// Trusted single-owner immediate read profile. Channel lifetime must enclose
// this activation. No timer, retained waiters, cross-owner cancellation,
// actor migration, combination operations, or guest lowering.
template <std::size_t Arms, std::size_t History, std::size_t ChannelCapacity,
          std::size_t MaxWaiters = 64>
class NativePolicyReadProbe final {
    static_assert(Arms > 0 && Arms <= 64 && History > 0);
    using Channel = NativeSelectableI64Channel<ChannelCapacity, MaxWaiters>;
    using Policy = oreslang::NativeReadyPolicy<History>;
    using I = std::int64_t;
public:
    struct Arm { Channel* channel; oreslang::ReadyPolicyConfig config; };
    enum class Kind { value, eof, miss, exhausted };
    // index == Arms means no winner. next_tick == -1 means no predicted timer.
    struct Outcome { Kind kind; std::size_t index; I value; I next_tick; };
private:
    const std::thread::id owner_ = std::this_thread::get_id();
    const std::array<Arm, Arms> arms_;
    std::array<std::optional<Policy>, Arms> policies_{};
    std::array<bool, Arms> retired_{};
    bool busy_ = false;
    I last_ = -1;
    std::size_t cursor_ = 0;
    struct BusyScope {
        bool& busy;
        explicit BusyScope(bool& b) : busy(b) { busy = true; }
        ~BusyScope() { busy = false; }
    };
public:
    explicit NativePolicyReadProbe(const std::array<Arm, Arms>& arms) : arms_(arms) {
        for (std::size_t i = 0; i < Arms; ++i) {
            if (!arms_[i].channel) throw std::invalid_argument("null read channel");
            for (std::size_t j = 0; j < i; ++j)
                if (arms_[i].channel == arms_[j].channel)
                    throw std::invalid_argument("aliased read channel");
            policies_[i].emplace(arms_[i].config);
            if (policies_[i]->probe(0) == oreslang::ReadyDecision::invalid)
                throw std::invalid_argument("invalid policy descriptor");
        }
    }
    NativePolicyReadProbe(const NativePolicyReadProbe&) = delete;
    NativePolicyReadProbe& operator=(const NativePolicyReadProbe&) = delete;

    Outcome try_read(I now) {
        if (std::this_thread::get_id() != owner_ || busy_)
            throw std::logic_error("policy probe requires serialized owner");
        if (now < 0 || now < last_) throw std::invalid_argument("invalid policy clock");
        BusyScope guard(busy_);
        last_ = now;
        std::array<bool, Arms> ready{};
        I earliest = -1;
        std::size_t live = 0;
        // Preflight all descriptors/deadlines before any read commits.
        for (std::size_t i = 0; i < Arms; ++i) {
            if (retired_[i]) continue;
            const auto d = policies_[i]->next_eligible(now);
            using D = oreslang::ReadyDeadlineKind;
            if (d.kind == D::invalid || d.kind == D::out_of_range)
                throw std::invalid_argument("invalid policy deadline");
            if (d.kind == D::exhausted) continue;
            ++live;
            if (d.kind == D::ready) ready[i] = true;
            if (d.kind == D::future && (earliest < 0 || d.tick < earliest))
                earliest = d.tick;
        }
        if (!live) return {Kind::exhausted, Arms, 0, -1};
        for (std::size_t k = 0; k < Arms; ++k) {
            const auto i = (cursor_ + k) % Arms;
            if (!ready[i]) continue;
            typename Channel::NotificationBatch notifications;
            const auto r = arms_[i].channel->try_read_result_deferred(notifications);
            if (r.status == Channel::ReadStatus::WouldBlock) continue;
            // The channel linearizes the read under its mutex. No other
            // thread has access to this private policy, and no notification
            // was dispatched. Charge at the exact same snapshot; it cannot
            // fail unless a runtime invariant has been violated.
            if (!policies_[i]->try_commit(now, true)) std::terminate();
            cursor_ = (i + 1) % Arms;
            const bool eof = r.status == Channel::ReadStatus::Eof;
            if (eof) retired_[i] = true;
            notifications.dispatch();
            return {eof ? Kind::eof : Kind::value, i, r.value, -1};
        }
        return {Kind::miss, Arms, 0, earliest};
    }
};

} // namespace oreslang::runtime
