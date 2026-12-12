#pragma once
#include <atomic>
#include <cstdint>
#include <stdexcept>

namespace oreslang::runtime::detail {
// A ledger belongs to exactly one registry incarnation for its entire lifetime.
// A caller must supply the trusted registry's process-local, non-reused identity.
class NativePubSubRegistryBinding final {
    std::atomic<std::uint64_t> registry_{0};
public:
    void bind(std::uint64_t identity) {
        if (!identity) throw std::invalid_argument("invalid registry identity");
        std::uint64_t expected = 0;
        if (registry_.compare_exchange_strong(expected, identity,
                std::memory_order_acq_rel, std::memory_order_acquire)) return;
        if (expected != identity)
            throw std::logic_error("foreign PubSub registry incarnation");
    }
};
} // namespace oreslang::runtime::detail
