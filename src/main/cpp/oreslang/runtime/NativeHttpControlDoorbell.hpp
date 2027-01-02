#pragma once

#include <atomic>
#include <cstdint>

namespace oreslang::runtime {

// Host-owned notification of already published work. This never admits
// guest DATA or grants scheduler authority. The scheduler charges each
// actual CONTROL publication; coalesced requests are counted separately.
class NativeHttpControlDoorbell final {
public:
    bool try_queue() noexcept {
        if (!pending_.exchange(true, std::memory_order_acq_rel)) return true;
        coalesced_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Called only when the scheduler claims the pending CONTROL turn,
    // before inspecting work. A later notification queues another turn.
    bool begin_turn() noexcept {
        return pending_.exchange(false, std::memory_order_acq_rel);
    }

    std::uint64_t coalesced() const noexcept {
        return coalesced_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<bool> pending_{false};
    std::atomic<std::uint64_t> coalesced_{0};
};

} // namespace oreslang::runtime
