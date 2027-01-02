#pragma once

// Bounded, caller-owned storage for a trusted native scheduler. The caller
// must keep this object alive until every user has joined.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

namespace atto::sharded_counter_v1 {

template<class T, std::size_t Capacity>
class Counter final {
    static_assert(Capacity >= 1 && Capacity <= 4096);
    static_assert(std::is_same_v<T, std::int64_t> || std::is_same_v<T, std::uint64_t>
                  || std::is_same_v<T, double>);

    struct alignas(128) Cell {
        std::atomic<T> word{0};
    };
    // Segment k covers [2^k, 2^(k+1)), clipped at Capacity. Once published,
    // no pointer changes, even if an in-flight add saw a larger active width.
    using Segments = std::array<std::unique_ptr<Cell[]>, std::bit_width(Capacity - 1)>;
    Segments segments_{};
    std::mutex resize_;
    // Publish active (low half) and high water (high half) together, after
    // initializing all newly reachable cells. Only resizers take the mutex.
    std::atomic<std::uint32_t> layout_{(1u << 16) | 1u};
    Cell first_;

    [[nodiscard]] bool grow(std::size_t retained, std::size_t width) noexcept {
        const auto begin = std::bit_width(retained - 1);
        const auto end = std::bit_width(width - 1);
        Segments pending{};
        for (auto k = begin; k < end; ++k) {
            const auto start = std::size_t{1} << k;
            pending[k].reset(new (std::nothrow) Cell[std::min(start, Capacity - start)]);
            if (!pending[k]) return false;
        }
        for (auto k = begin; k < end; ++k) segments_[k] = std::move(pending[k]);
        return true;
    }

    // The caller must acquire a layout that covers index first.
    template<class Self>
    static auto& cell(Self& self, std::size_t index) noexcept {
        if (index == 0) return self.first_;
        const auto k = std::bit_width(index) - 1;
        auto& segment = self.segments_[k][index - (std::size_t{1} << k)];
        if constexpr (std::is_const_v<Self>) return std::as_const(segment);
        else return segment;
    }

public:
    [[nodiscard]] bool set_parallelism(std::int64_t width) noexcept {
        if (width < 1 || width > static_cast<std::int64_t>(Capacity)) return false;
        const auto active = static_cast<std::uint32_t>(width);
        std::lock_guard lock(resize_);
        const auto retained = layout_.load(std::memory_order_relaxed) >> 16;
        if (active > retained && !grow(retained, active)) return false;
        layout_.store((std::max(retained, active) << 16) | active, std::memory_order_release);
        return true;
    }

    void add(std::size_t worker_slot, T delta) noexcept {
        const auto active = layout_.load(std::memory_order_acquire) & 0xffffu;
        cell(*this, worker_slot % active).word.fetch_add(delta, std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t retained_shards() const noexcept {
        return layout_.load(std::memory_order_acquire) >> 16;
    }

    [[nodiscard]] std::optional<T> load_shard(std::size_t index) const noexcept {
        if (index >= retained_shards()) return std::nullopt;
        return cell(*this, index).word.load(std::memory_order_relaxed);
    }
};

} // namespace atto::sharded_counter_v1
