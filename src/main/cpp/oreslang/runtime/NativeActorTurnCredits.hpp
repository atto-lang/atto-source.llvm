#pragma once
#include "MonotonicDomainV1.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>

namespace oreslang::runtime {

/**
 * Host-side fixed-capacity, nonparking physical actor turn credits.
 *
 * This is NOT attached to NativeActorScheduler or source actor dispatch yet.
 * The current scheduler/execution authority still grants one exclusive actor
 * claim. Do not use this gate alone to bypass that authority or to run the
 * same actor's mutable heap on multiple native carriers.
 *
 * No heap allocation, trace GC, locks, waiting or guest callbacks in try_acquire,
 * release, retire, or in_flight. CAS failure returns immediately.
 */
class NativeActorTurnCredits final {
public:
    static constexpr std::size_t default_capacity = 1;
    static constexpr std::size_t maximum_capacity = 3;

    struct Claim {
        std::uint8_t slot;
        std::uint64_t ticket;
    };

    explicit NativeActorTurnCredits(std::size_t capacity = default_capacity)
        : capacity_(capacity) {
        if (capacity < 1 || capacity > maximum_capacity)
            throw std::invalid_argument("physical actor turn capacity must be in 1..3");
        for (auto& ticket : tickets_)
            ticket.store(0, std::memory_order_relaxed);
    }

    NativeActorTurnCredits(const NativeActorTurnCredits&) = delete;
    NativeActorTurnCredits& operator=(const NativeActorTurnCredits&) = delete;

    std::size_t capacity() const noexcept { return capacity_; }

    std::optional<Claim> try_acquire() noexcept {
        if (retired_.load(std::memory_order_acquire)) return std::nullopt;
        for (std::size_t i = 0; i < capacity_; ++i) {
            auto current = tickets_[i].load(std::memory_order_acquire);
            if ((current & 1u) != 0 || current >= std::numeric_limits<std::uint64_t>::max() - 1)
                continue;
            if (!tickets_[i].compare_exchange_strong(
                    current, current + 1, std::memory_order_acq_rel,
                    std::memory_order_relaxed))
                continue; // collision: no spinning/parking on the carrier
            Claim claim{static_cast<std::uint8_t>(i), current + 1};
            if (retired_.load(std::memory_order_acquire)) {
                (void)release(claim); // close wins late admission
                return std::nullopt;
            }
            return claim;
        }
        return std::nullopt;
    }

    // A copied/stale ticket cannot retire a later claim; terminal release
    // is single-winner. The host must also authenticate actor/thread identity.
    bool release(Claim claim) noexcept {
        if (claim.slot >= capacity_ || (claim.ticket & 1u) == 0
                || claim.ticket == std::numeric_limits<std::uint64_t>::max())
            return false;
        auto expected = claim.ticket;
        return tickets_[claim.slot].compare_exchange_strong(
            expected, claim.ticket + 1, std::memory_order_acq_rel,
            std::memory_order_relaxed);
    }

    void retire() noexcept { retired_.store(true, std::memory_order_release); }
    bool is_retired() const noexcept { return retired_.load(std::memory_order_acquire); }

    std::size_t in_flight() const noexcept {
        std::size_t total = 0;
        for (std::size_t i = 0; i < capacity_; ++i)
            total += (tickets_[i].load(std::memory_order_acquire) & 1u) != 0;
        return total;
    }

private:
    const std::size_t capacity_;
    std::array<std::atomic<std::uint64_t>, maximum_capacity> tickets_{};
    std::atomic<bool> retired_{false};
// Standalone host-only physical-turn credits; not attached to NativeActorScheduler.
// The scheduler must still authenticate execution authority and join callers.
// No allocation in the valid acquire/release/retire paths. Lock-freedom
// depends on the target's atomic implementation. Owner lifetime is external.
class NativeActorTurnCredits final {
 public:
  static constexpr std::size_t default_capacity = 1;
  static constexpr std::size_t maximum_capacity = 3;
  class Claim final {
    friend class NativeActorTurnCredits;
    std::uint64_t domain_, ticket_;
    std::uint8_t slot_;
    Claim(std::uint64_t domain, std::uint64_t ticket, std::uint8_t slot) noexcept
        : domain_(domain), ticket_(ticket), slot_(slot) {}
   public:
    std::uint8_t slot() const noexcept { return slot_; }
    Claim(const Claim&) = default;
    Claim& operator=(const Claim&) = default;
  };

  explicit NativeActorTurnCredits(std::size_t maximum = default_capacity)
      : maximum_(checked_maximum(maximum)), domain_(issue_domain()) {}
  NativeActorTurnCredits(const NativeActorTurnCredits&) = delete;
  NativeActorTurnCredits& operator=(const NativeActorTurnCredits&) = delete;

  std::size_t capacity() const noexcept { return maximum_; }
  bool is_retired() const noexcept {
    return (admission_.load(std::memory_order_acquire) & sealed_bit) != 0;
  }
  // Observational count only; never use this alone for reclamation.
  std::size_t in_flight() const noexcept {
    std::size_t count = 0;
    for (std::size_t i = 0; i < maximum_; ++i)
      count += (tickets_[i].load(std::memory_order_acquire) & 1u) != 0;
    return count;
  }
  std::optional<Claim> try_acquire() noexcept {
    auto state = admission_.load(std::memory_order_acquire);
    for (;;) {
      if ((state & sealed_bit) || state == sealed_bit - 1) return std::nullopt;
      if (admission_.compare_exchange_weak(state, state + 1,
              std::memory_order_acq_rel, std::memory_order_acquire)) break;
    }
    // Retirement must account for acquisitions that began before sealing.
    struct Finish {
      std::atomic<std::uint64_t>& admission;
      ~Finish() noexcept { admission.fetch_sub(1, std::memory_order_acq_rel); }
    } finish{admission_};
    for (std::size_t i = 0; i < maximum_; ++i) {
      auto prior = tickets_[i].load(std::memory_order_acquire);
      if ((prior & 1u) || prior >= std::numeric_limits<std::uint64_t>::max() - 1)
        continue;
      if (!tickets_[i].compare_exchange_strong(prior, prior + 1,
              std::memory_order_acq_rel, std::memory_order_relaxed)) continue;
      Claim claim(domain_, prior + 1, static_cast<std::uint8_t>(i));
      if (is_retired()) {
        (void)release(claim);
        return std::nullopt;
      }
      return claim;
    }
    return std::nullopt;
  }
  bool release(Claim claim) noexcept {
    if (claim.domain_ != domain_ || claim.slot_ >= maximum_ || !(claim.ticket_ & 1u) ||
        claim.ticket_ == std::numeric_limits<std::uint64_t>::max()) return false;
    auto expected = claim.ticket_;
    return tickets_[claim.slot_].compare_exchange_strong(expected, claim.ticket_ + 1,
        std::memory_order_acq_rel, std::memory_order_relaxed);
  }
  void retire() noexcept { admission_.fetch_or(sealed_bit, std::memory_order_acq_rel); }
  // Once sealed with no in-flight acquisitions, no new ticket can appear.
  // External owners must still join callers before destroying this object.
  bool quiescent() const noexcept {
    return admission_.load(std::memory_order_acquire) == sealed_bit && in_flight() == 0;
  }

 private:
  static constexpr std::uint64_t sealed_bit = std::uint64_t{1} << 63;
  inline static MonotonicDomainV1 domains_{};
  static std::size_t checked_maximum(std::size_t maximum) {
    if (maximum < 1 || maximum > maximum_capacity)
      throw std::invalid_argument("actor physical turns must be 1..3");
    return maximum;
  }
  static std::uint64_t issue_domain() {
    const auto domain = domains_.try_issue();
    if (!domain) throw std::overflow_error("actor credit domain exhausted");
    return domain;
  }
  const std::size_t maximum_;
  const std::uint64_t domain_;
  std::array<std::atomic<std::uint64_t>, maximum_capacity> tickets_{};
  std::atomic<std::uint64_t> admission_{0};
};
} // namespace oreslang::runtime
