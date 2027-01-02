#pragma once
#include "MultiPoolScopedAllocationV1.hpp"
#include <cstddef>
#include <functional>
#include <memory>
#include <new>

namespace atto_multi_pool_v1 {
// Trusted, synchronous host scope. Backing supplies malloc-equivalent aligned
// storage; factory and destructor may not reenter, retain or publish storage.
// Factory owns its own partial construction until it returns a T prvalue.
// A throwing factory rolls back the completed prefix before storage/refund.
// Ledger and backing outlive scope. Not a native guest ABI or async protocol.
template<class T, std::size_t Slots, class Backing = MallocBacking>
class ConstructedArray final {
    static_assert(std::is_object_v<T> && !std::is_array_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>);
    static_assert(std::is_nothrow_destructible_v<T>);
    static_assert(alignof(T) <= alignof(std::max_align_t));
    using L = Ledger<1, Slots>;
    ScopedAllocation<1, Slots, Backing> storage_;
    std::size_t count_ = 0;
    static typename L::Request request(std::size_t n) noexcept {
        if (n == 0 || n > std::numeric_limits<std::size_t>::max() / sizeof(T)
            || n > std::numeric_limits<std::uint64_t>::max() / sizeof(T)) return {};
        return {static_cast<std::uint64_t>(n * sizeof(T))};
    }
    void* address(std::size_t i) const noexcept {
        return static_cast<std::byte*>(storage_.data(0)) + i * sizeof(T);
    }
    void clear() noexcept {
        while (count_ != 0) {
            --count_;
            std::destroy_at(std::launder(static_cast<T*>(address(count_))));
        }
    }
public:
    template<class Factory>
    ConstructedArray(L& ledger, Backing& backing, std::size_t n, Factory&& factory)
        : storage_(ledger, backing, request(n)) {
        static_assert(std::is_same_v<std::invoke_result_t<Factory&, std::size_t>, T>);
        if (!storage_.valid()) return;
        try {
            for (; count_ < n; ++count_)
                ::new (address(count_)) T(std::invoke(factory, count_));
        } catch (...) {
            clear();
            throw;
        }
    }
    ~ConstructedArray() noexcept { clear(); }
    ConstructedArray(const ConstructedArray&) = delete;
    ConstructedArray& operator=(const ConstructedArray&) = delete;
    ConstructedArray(ConstructedArray&&) = delete;
    ConstructedArray& operator=(ConstructedArray&&) = delete;
    [[nodiscard]] bool valid() const noexcept { return storage_.valid(); }
    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    [[nodiscard]] T* at(std::size_t i) const noexcept {
        return i < count_ ? std::launder(static_cast<T*>(address(i))) : nullptr;
    }
};
} // namespace atto_multi_pool_v1
