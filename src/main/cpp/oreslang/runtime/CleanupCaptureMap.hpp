#pragma once
#include <cstdint>

namespace oreslang::runtime {
// Scalar cleanup ordinal-mask arithmetic; no frame ownership or dispatch authority.
struct CleanupCaptureMap final {
private:
    static constexpr std::uint64_t prefix_bits(unsigned count) noexcept {
        return count == 64 ? UINT64_MAX : (std::uint64_t{1} << count) - 1;
    }
public:
    static constexpr bool try_prefix(int count, std::uint64_t& out) noexcept {
        if (count < 0 || count > 64) return false;
        out = prefix_bits(static_cast<unsigned>(count));
        return true;
    }
    static constexpr bool valid(int capacity, std::uint64_t mask) noexcept {
        return capacity >= 0 && capacity <= 64 &&
            (mask & ~prefix_bits(static_cast<unsigned>(capacity))) == 0 &&
            (mask & (mask + 1)) == 0;
    }
    static constexpr int count(std::uint64_t mask) noexcept {
        int n = 0;
        while (mask) { mask &= mask - 1; ++n; }
        return n;
    }
    static constexpr int next_init(int capacity, std::uint64_t mask) noexcept {
        if (!valid(capacity, mask)) return -1;
        const int n = count(mask);
        return n < capacity ? n : -1;
    }
    static constexpr int next_drop(int capacity, std::uint64_t mask) noexcept {
        return valid(capacity, mask) ? count(mask) - 1 : -1;
    }
    static constexpr bool complete(int capacity, std::uint64_t mask) noexcept {
        return valid(capacity, mask) && mask == prefix_bits(static_cast<unsigned>(capacity));
    }
};
} // namespace oreslang::runtime
