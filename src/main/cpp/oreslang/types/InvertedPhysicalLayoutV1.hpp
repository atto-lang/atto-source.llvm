#pragma once
// Bounded physical layout descriptor for typed inverted scalar schemas.
// Planning only: this does not allocate storage, emit LLVM IR, or admit guest
// execution. The owner/borrow verifier must separately authorize any lowering.
#include "oreslang/types/InvertedTypedPlan.hpp"
#include <algorithm>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace oreslang::dop::abi {

enum class PhysicalLayoutKind { Aos, Soa, Aosoa };

class PhysicalLayoutPlanV1 final {
    PhysicalLayoutKind kind_;
    std::size_t capacity_;
    std::size_t tile_width_;
    std::size_t row_stride_ = 0;
    std::size_t tile_stride_ = 0;
    std::size_t total_bytes_ = 0;
    std::vector<std::size_t> field_bases_;
    std::vector<std::size_t> field_widths_;

    static std::size_t align_up(std::size_t value, std::size_t alignment,
                                std::size_t limit) {
        if (alignment == 0 || (alignment & (alignment - 1)) != 0)
            throw std::invalid_argument("physical layout alignment must be a power of two");
        const auto mask = alignment - 1;
        const auto padding = (alignment - (value & mask)) & mask;
        if (value > limit || padding > limit - value)
            throw std::overflow_error("physical layout alignment exceeds byte budget");
        return value + padding;
    }

    static std::size_t checked_product(std::size_t a, std::size_t b,
                                       std::size_t limit) {
        if (a != 0 && b > limit / a)
            throw std::overflow_error("physical layout extent exceeds byte budget");
        return a * b;
    }

public:
    static constexpr std::size_t kMaxBytes = 16u * 1024u * 1024u;
    static constexpr std::size_t kMaxAosoaLanes = 1024u;

    static PhysicalLayoutPlanV1 make(const hir::Layout& schema,
                                     PhysicalLayoutKind kind,
                                     std::size_t capacity,
                                     std::size_t tile_width = 1,
                                     std::size_t max_bytes = kMaxBytes) {
        if (schema.columns() == 0 || schema.columns() > 64)
            throw std::invalid_argument("physical layout requires 1..64 scalar fields");
        if (capacity == 0)
            throw std::invalid_argument("physical layout capacity must be positive");
        if (max_bytes == 0 || max_bytes > kMaxBytes)
            throw std::invalid_argument("physical layout byte budget outside v1 limit");
        if (kind == PhysicalLayoutKind::Aosoa) {
            if (tile_width == 0 || tile_width > kMaxAosoaLanes ||
                (tile_width & (tile_width - 1)) != 0)
                throw std::invalid_argument("AoSoA tile width must be a power of two in 1..1024");
        } else if (tile_width != 1) {
            throw std::invalid_argument("tile width applies only to AoSoA");
        }

        PhysicalLayoutPlanV1 plan(kind, capacity, tile_width);
        std::size_t cursor = 0;
        std::size_t max_alignment = 1;
        for (std::size_t column = 0; column < schema.columns(); ++column) {
            const auto width = schema.column(column).element_bytes;
            if (width != 1 && width != 8)
                throw std::invalid_argument("unsupported physical scalar width in ABI v1");
            const auto alignment = width; // bool is byte-aligned; i64/f64 are 8-byte aligned.
            max_alignment = std::max(max_alignment, alignment);
            cursor = align_up(cursor, alignment, max_bytes);
            plan.field_bases_.push_back(cursor);
            plan.field_widths_.push_back(width);

            std::size_t extent = width;
            if (kind == PhysicalLayoutKind::Soa)
                extent = checked_product(capacity, width, max_bytes);
            else if (kind == PhysicalLayoutKind::Aosoa)
                extent = checked_product(tile_width, width, max_bytes);
            if (extent > max_bytes - cursor)
                throw std::overflow_error("physical layout extent exceeds byte budget");
            cursor += extent;
        }

        if (kind == PhysicalLayoutKind::Aos) {
            plan.row_stride_ = align_up(cursor, max_alignment, max_bytes);
            plan.total_bytes_ = checked_product(plan.row_stride_, capacity, max_bytes);
        } else if (kind == PhysicalLayoutKind::Soa) {
            plan.total_bytes_ = cursor;
        } else {
            plan.tile_stride_ = align_up(cursor, max_alignment, max_bytes);
            const auto blocks = capacity / tile_width + (capacity % tile_width != 0);
            plan.total_bytes_ = checked_product(plan.tile_stride_, blocks, max_bytes);
        }
        if (plan.total_bytes_ > max_bytes)
            throw std::overflow_error("physical layout total exceeds byte budget");
        return plan;
    }

    PhysicalLayoutKind kind() const noexcept { return kind_; }
    std::size_t capacity() const noexcept { return capacity_; }
    std::size_t columns() const noexcept { return field_bases_.size(); }
    std::size_t tile_width() const noexcept { return tile_width_; }
    std::size_t row_stride() const noexcept { return row_stride_; }
    std::size_t tile_stride() const noexcept { return tile_stride_; }
    std::size_t total_bytes() const noexcept { return total_bytes_; }
    std::size_t field_base(std::size_t column) const { return field_bases_.at(column); }
    std::size_t field_width(std::size_t column) const { return field_widths_.at(column); }

    std::size_t offset(std::size_t row, std::size_t column) const {
        if (row >= capacity_)
            throw std::out_of_range("physical layout row outside logical capacity");
        const auto base = field_bases_.at(column);
        const auto width = field_widths_.at(column);
        std::size_t result = base;
        if (kind_ == PhysicalLayoutKind::Aos) {
            if (row != 0 && row_stride_ > (total_bytes_ - base) / row)
                throw std::overflow_error("AoS row offset overflow");
            result += row * row_stride_;
        } else if (kind_ == PhysicalLayoutKind::Soa) {
            result += row * width; // construction bounded capacity * width.
        } else {
            const auto block = row / tile_width_;
            const auto lane = row % tile_width_;
            if (block != 0 && tile_stride_ > (total_bytes_ - base) / block)
                throw std::overflow_error("AoSoA block offset overflow");
            result += block * tile_stride_;
            result += lane * width;
        }
        if (result > total_bytes_ || width > total_bytes_ - result ||
            result % width != 0)
            throw std::out_of_range("physical scalar cell outside aligned allocation");
        return result;
    }

private:
    PhysicalLayoutPlanV1(PhysicalLayoutKind kind, std::size_t capacity,
                         std::size_t tile_width)
        : kind_(kind), capacity_(capacity), tile_width_(tile_width) {}
};

} // namespace oreslang::dop::abi
