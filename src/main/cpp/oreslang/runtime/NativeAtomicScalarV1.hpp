#pragma once

// Native Atto atomic scalar slice from #801, NOT guest-language instruction lowering.
// No allocation, GC, worker threads or OS synchronization are created here.
// Callers must provide compiler-verified Send/Sync and allocator provenance.

#include <atomic>
#include <cstddef>
#include <concepts>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace oreslang::runtime::native_ownership_v1 {

enum class Ordering : std::uint8_t {
    Relaxed, Acquire, Release, AcqRel, SeqCst
};
enum class AtomicStatus : std::uint8_t {
    Ok, InvalidOrder, InvalidOutput, Mismatch, Overflow
};

inline constexpr bool is_load_order(Ordering order) noexcept {
    return order == Ordering::Relaxed || order == Ordering::Acquire
        || order == Ordering::SeqCst;
}
inline constexpr bool is_store_order(Ordering order) noexcept {
    return order == Ordering::Relaxed || order == Ordering::Release
        || order == Ordering::SeqCst;
}
inline constexpr bool is_rmw_order(Ordering order) noexcept {
    return order == Ordering::Relaxed || order == Ordering::Acquire
        || order == Ordering::Release || order == Ordering::AcqRel
        || order == Ordering::SeqCst;
}
inline constexpr bool is_cas_order(Ordering success, Ordering failure) noexcept {
    switch (success) {
    case Ordering::Relaxed: return failure == Ordering::Relaxed;
    case Ordering::Acquire:
        return failure == Ordering::Relaxed || failure == Ordering::Acquire;
    case Ordering::Release: return failure == Ordering::Relaxed;
    case Ordering::AcqRel:
        return failure == Ordering::Relaxed || failure == Ordering::Acquire;
    case Ordering::SeqCst:
        return failure == Ordering::Relaxed || failure == Ordering::Acquire
            || failure == Ordering::SeqCst;
    }
    return false;
}
inline constexpr std::memory_order native_order(Ordering order) noexcept {
    switch (order) {
    case Ordering::Relaxed: return std::memory_order_relaxed;
    case Ordering::Acquire: return std::memory_order_acquire;
    case Ordering::Release: return std::memory_order_release;
    case Ordering::AcqRel: return std::memory_order_acq_rel;
    case Ordering::SeqCst: return std::memory_order_seq_cst;
    }
    // This fallback is never executed by a valid public operation.
    return std::memory_order_seq_cst;
}

// A rejected arithmetic operation observes a value but does not publish a
// write. Preserve the load component of the requested RMW order, including
// SC observation and acquire on acq_rel. Release alone has no load component.
inline constexpr std::memory_order arithmetic_observation_order(Ordering order) noexcept {
    switch (order) {
    case Ordering::Acquire:
    case Ordering::AcqRel: return std::memory_order_acquire;
    case Ordering::SeqCst: return std::memory_order_seq_cst;
    default: return std::memory_order_relaxed;
    }
}

template <typename T>
concept SupportedAtomicScalar =
    std::is_integral_v<T> && !std::is_const_v<T> &&
    (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8) &&
    std::atomic<T>::is_always_lock_free;

// Lock-free is intentionally a target compile-time requirement. Do not
// substitute an OS mutex or an ordinary read/write on unsupported targets.
template <SupportedAtomicScalar T>
class AtomicScalar final {
public:
    explicit AtomicScalar(T initial) noexcept : value_(initial) { }
    AtomicScalar(const AtomicScalar&) = delete;
    AtomicScalar& operator=(const AtomicScalar&) = delete;
    AtomicScalar(AtomicScalar&&) = delete;
    AtomicScalar& operator=(AtomicScalar&&) = delete;

    AtomicStatus load(T* out, Ordering order = Ordering::SeqCst) const noexcept {
        if (!out) return AtomicStatus::InvalidOutput;
        if (!is_load_order(order)) return AtomicStatus::InvalidOrder;
        *out = value_.load(native_order(order));
        return AtomicStatus::Ok;
    }
    AtomicStatus store(T next, Ordering order = Ordering::SeqCst) noexcept {
        if (!is_store_order(order)) return AtomicStatus::InvalidOrder;
        value_.store(next, native_order(order));
        return AtomicStatus::Ok;
    }
    AtomicStatus swap(T next, T* previous,
                      Ordering order = Ordering::SeqCst) noexcept {
        if (!previous) return AtomicStatus::InvalidOutput;
        if (!is_rmw_order(order)) return AtomicStatus::InvalidOrder;
        *previous = value_.exchange(next, native_order(order));
        return AtomicStatus::Ok;
    }
    AtomicStatus compare_exchange(T* expected, T desired, Ordering success,
                                  Ordering failure, bool weak = false) noexcept {
        if (!expected) return AtomicStatus::InvalidOutput;
        if (!is_cas_order(success, failure)) return AtomicStatus::InvalidOrder;
        const bool matched = weak
            ? value_.compare_exchange_weak(*expected, desired,
                                           native_order(success), native_order(failure))
            : value_.compare_exchange_strong(*expected, desired,
                                             native_order(success), native_order(failure));
        return matched ? AtomicStatus::Ok : AtomicStatus::Mismatch;
    }

    // Checked arithmetic is required by the guest Atomic<int> contract.
    // An overflow return is linearized at an observed atomic value and does
    // not mutate the cell or the caller's previous-value output. Every failed
    // CAS retries arithmetic from the latest atomically observed value.
    // LLVM/Clang/GCC support the builtins for signed and unsigned scalars.
    AtomicStatus fetch_add(T delta, T* previous,
                           Ordering order = Ordering::SeqCst) noexcept
        requires (!std::is_same_v<T, bool>) {
        if (!previous) return AtomicStatus::InvalidOutput;
        if (!is_rmw_order(order)) return AtomicStatus::InvalidOrder;
        const auto observation = arithmetic_observation_order(order);
        T observed = value_.load(observation);
        for (;;) {
            T next = 0;
            if (__builtin_add_overflow(observed, delta, &next))
                return AtomicStatus::Overflow;
            if (value_.compare_exchange_strong(
                    observed, next, native_order(order), observation)) {
                *previous = observed;
                return AtomicStatus::Ok;
            }
        }
    }
    AtomicStatus fetch_sub(T delta, T* previous,
                           Ordering order = Ordering::SeqCst) noexcept
        requires (!std::is_same_v<T, bool>) {
        if (!previous) return AtomicStatus::InvalidOutput;
        if (!is_rmw_order(order)) return AtomicStatus::InvalidOrder;
        const auto observation = arithmetic_observation_order(order);
        T observed = value_.load(observation);
        for (;;) {
            T next = 0;
            if (__builtin_sub_overflow(observed, delta, &next))
                return AtomicStatus::Overflow;
            if (value_.compare_exchange_strong(
                    observed, next, native_order(order), observation)) {
                *previous = observed;
                return AtomicStatus::Ok;
            }
        }
    }
    AtomicStatus fetch_and(T mask, T* previous,
                           Ordering order = Ordering::SeqCst) noexcept
        requires (!std::is_same_v<T, bool>) {
        if (!previous) return AtomicStatus::InvalidOutput;
        if (!is_rmw_order(order)) return AtomicStatus::InvalidOrder;
        *previous = value_.fetch_and(mask, native_order(order));
        return AtomicStatus::Ok;
    }
    AtomicStatus fetch_or(T mask, T* previous,
                          Ordering order = Ordering::SeqCst) noexcept
        requires (!std::is_same_v<T, bool>) {
        if (!previous) return AtomicStatus::InvalidOutput;
        if (!is_rmw_order(order)) return AtomicStatus::InvalidOrder;
        *previous = value_.fetch_or(mask, native_order(order));
        return AtomicStatus::Ok;
    }
    AtomicStatus fetch_xor(T mask, T* previous,
                           Ordering order = Ordering::SeqCst) noexcept
        requires (!std::is_same_v<T, bool>) {
        if (!previous) return AtomicStatus::InvalidOutput;
        if (!is_rmw_order(order)) return AtomicStatus::InvalidOrder;
        *previous = value_.fetch_xor(mask, native_order(order));
        return AtomicStatus::Ok;
    }

private:
    std::atomic<T> value_;
};

} // namespace oreslang::runtime::native_ownership_v1
