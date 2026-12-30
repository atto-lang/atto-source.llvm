#pragma once

// Bounded, caller-owned storage for a trusted native scheduler. The caller
// must keep this object alive until every user has joined.
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace atto::sharded_counter_v1 {

template<class T, std::size_t Capacity>
class Counter final {
    static_assert(Capacity >= 1 && Capacity <= 4096);
    static_assert(std::is_same_v<T, std::int64_t> || std::is_same_v<T, std::uint64_t>
                  || std::is_same_v<T, double>);

    struct alignas(128) Cell {
        std::atomic<T> word{0};
    };
    // Publish active (low half) and high water (high half) together.
    // All cells are initialized before sharing. No resize reclaims a cell.
    std::atomic<std::uint32_t> layout_{(1u << 16) | 1u};
    std::array<Cell, Capacity> cells_{};

public:
    [[nodiscard]] bool set_parallelism(std::int64_t width) noexcept {
        if (width < 1 || width > static_cast<std::int64_t>(Capacity)) return false;
        const auto active = static_cast<std::uint32_t>(width);
        auto old = layout_.load(std::memory_order_relaxed);
        for (;;) {
            const auto retained = old >> 16;
            const auto desired = ((retained > active ? retained : active) << 16) | active;
            if (old == desired || layout_.compare_exchange_weak(
                    old, desired, std::memory_order_relaxed)) return true;
        }
    }

    void add(std::size_t worker_slot, T delta) noexcept {
        const auto active = layout_.load(std::memory_order_relaxed) & 0xffffu;
        cells_[worker_slot % active].word.fetch_add(delta, std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t retained_shards() const noexcept {
        return layout_.load(std::memory_order_relaxed) >> 16;
    }

    [[nodiscard]] std::optional<T> load_shard(std::size_t index) const noexcept {
        if (index >= retained_shards()) return std::nullopt;
        return cells_[index].word.load(std::memory_order_relaxed);
    }
};

} // namespace atto::sharded_counter_v1
