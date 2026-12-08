#pragma once
#include <cstddef>
#include <stdexcept>

namespace oreslang::dop::mir {
// Runtime row accounting only. The owner serializes all operations with its
// mutex; this helper neither records compiler HIR nor grants pointer authority.
class InvertedRuntimeRowsV1 final {
    const std::size_t capacity_;
    std::size_t length_ = 0;
public:
    explicit InvertedRuntimeRowsV1(std::size_t capacity) : capacity_(capacity) {
        if (capacity == 0) throw std::invalid_argument("runtime row capacity must be positive");
    }
    std::size_t capacity() const noexcept { return capacity_; }
    std::size_t length() const noexcept { return length_; }
    void check_row(std::size_t row) const {
        if (row >= length_) throw std::out_of_range("row not initialized");
    }
    std::size_t append() {
        if (length_ >= capacity_) throw std::out_of_range("runtime row capacity exceeded");
        return length_++;
    }
};
}
