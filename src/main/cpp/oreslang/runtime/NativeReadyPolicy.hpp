#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace oreslang {
// Host runtime substrate only. The select coordinator MUST serialize all access
// and commit the policy and channel ownership at the same linearization point.
// This class is not a reservation coordinator, timer, or guest lowering.
struct ReadyPolicyConfig {
    std::int64_t rate, period, burst, cooldown, limit;
};
enum class ReadyDecision { eligible, blocked, invalid };
enum class ReadyDeadlineKind { ready, future, exhausted, out_of_range, invalid };
struct ReadyDeadline { ReadyDeadlineKind kind; std::int64_t tick; };

template <std::size_t Capacity>
class NativeReadyPolicy {
    static_assert(Capacity > 0);
    using I = std::int64_t;
    static constexpr I max = std::numeric_limits<I>::max();
    const ReadyPolicyConfig config_;
    const bool valid_;
    std::array<I, Capacity> history_{};
    std::size_t head_ = 0, size_ = 0;
    I credit_ = 0, last_ = 0, count_ = 0;
    bool committed_ = false;

    static bool valid(ReadyPolicyConfig p) noexcept {
        if (p.rate < 0 || p.period < 0 || p.burst < 0 || p.cooldown < 0 || p.limit < 0)
            return false;
        if (static_cast<std::uint64_t>(p.rate) > Capacity) return false;
        if (p.rate == 0) return p.period == 0 && p.burst == 0;
        return p.period > 0 && p.burst <= p.rate &&
               (p.burst == 0 || p.burst <= max / p.period);
    }
    struct Check { ReadyDecision decision; std::size_t expired; I credit; };
    Check check(I now) const noexcept {
        if (!valid_ || now < 0 || (committed_ && now < last_))
            return {ReadyDecision::invalid, 0, 0};
        if ((config_.limit && count_ >= config_.limit) ||
            (committed_ && now - last_ < config_.cooldown))
            return {ReadyDecision::blocked, 0, 0};
        std::size_t expired = 0;
        while (expired < size_ && now - history_[(head_ + expired) % Capacity] >= config_.period)
            ++expired;
        if (config_.rate && size_ - expired >= static_cast<std::size_t>(config_.rate))
            return {ReadyDecision::blocked, expired, 0};
        I available = credit_;
        if (config_.burst) {
            const I cap = config_.burst * config_.period;
            const I gap = cap - credit_;
            const I threshold = gap / config_.rate + (gap % config_.rate != 0);
            const I delta = now - last_;
            // Saturate before multiplying; in the other branch product < gap.
            available = delta >= threshold ? cap : credit_ + config_.rate * delta;
            if (available < config_.period) return {ReadyDecision::blocked, expired, available};
        }
        return {ReadyDecision::eligible, expired, available};
    }
public:
    explicit NativeReadyPolicy(ReadyPolicyConfig p) noexcept
        : config_(p), valid_(valid(p)), credit_(valid_ ? p.burst * p.period : 0) {}
    NativeReadyPolicy(const NativeReadyPolicy&) = delete;
    NativeReadyPolicy& operator=(const NativeReadyPolicy&) = delete;
    ReadyDecision probe(I now) const noexcept { return check(now).decision; }
    // Advisory only; the coordinator must revalidate at the actual commit.
    ReadyDeadline next_eligible(I now) const noexcept {
        if (!valid_ || now < 0 || (committed_ && now < last_))
            return {ReadyDeadlineKind::invalid, 0};
        if (config_.limit && count_ >= config_.limit)
            return {ReadyDeadlineKind::exhausted, 0};
        I delay = 0;
        const auto include = [&delay](I n) { if (n > delay) delay = n; };
        if (committed_) include(config_.cooldown - (now - last_));
        std::size_t expired = 0;
        while (expired < size_ && now - history_[(head_ + expired) % Capacity] >= config_.period)
            ++expired;
        if (config_.rate && size_ - expired >= static_cast<std::size_t>(config_.rate))
            include(config_.period - (now - history_[head_]));
        if (config_.burst) {
            const I cap = config_.burst * config_.period;
            const I gap = cap - credit_;
            const I threshold = gap / config_.rate + (gap % config_.rate != 0);
            const I delta = now - last_;
            const I available = delta >= threshold ? cap : credit_ + config_.rate * delta;
            const I missing = config_.period - available;
            if (missing > 0) include(missing / config_.rate + (missing % config_.rate != 0));
        }
        if (delay > max - now) return {ReadyDeadlineKind::out_of_range, 0};
        return {delay ? ReadyDeadlineKind::future : ReadyDeadlineKind::ready, now + delay};
    }
    // Call only at the already-authorized commit boundary, not on readiness.
    // False means no channel effect and no policy-state mutation.
    bool try_commit(I now, bool authorized) noexcept {
        if (!authorized) return false;
        const auto c = check(now);
        if (c.decision != ReadyDecision::eligible) return false;
        if (config_.rate) {
            head_ = (head_ + c.expired) % Capacity;
            size_ -= c.expired;
            history_[(head_ + size_) % Capacity] = now;
            ++size_;
        }
        if (config_.burst) credit_ = c.credit - config_.period;
        if (config_.limit) ++count_; // bounded by limit, including INT64_MAX
        last_ = now;
        committed_ = true;
        return true;
    }
};
} // namespace oreslang
