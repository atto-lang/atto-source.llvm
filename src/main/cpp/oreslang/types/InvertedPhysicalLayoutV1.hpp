#pragma once
// Bridge checked inverted scalar schema metadata to the canonical DOP
// heterogeneous physical-layout engine. This is a typed planning adapter only;
// it does not allocate memory, emit LLVM IR, or authorize guest execution.
#include "oreslang/types/DopPhysicalLayoutV1.hpp"
#include "oreslang/types/InvertedTypedPlan.hpp"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

namespace oreslang::dop::mir {

class InvertedPhysicalLayoutPlanV1 final {
    hir::Layout schema_;
    physical_v1::TypedPhysicalPlan physical_;

    static std::vector<physical_v1::TypedField> fields_for(const hir::Layout& schema) {
        std::vector<physical_v1::TypedField> fields;
        fields.reserve(schema.columns());
        for (std::size_t i = 0; i < schema.columns(); ++i) {
            const auto& column = schema.column(i);
            const auto width = static_cast<std::uint32_t>(column.element_bytes);
            if (width != 1 && width != 8)
                throw std::invalid_argument("unsupported inverted scalar width for physical ABI v1");
            fields.push_back({column.name, width, width});
        }
        return fields;
    }

    static std::uint64_t checked_rows(std::uint64_t rows) {
        if (rows == 0)
            throw std::invalid_argument("inverted physical layout capacity must be positive");
        return rows;
    }
    static std::uint64_t checked_budget(std::uint64_t bytes) {
        constexpr std::uint64_t kMaxBytes = 16u * 1024u * 1024u;
        if (bytes == 0 || bytes > kMaxBytes)
            throw std::invalid_argument("inverted physical layout budget outside ABI v1 limit");
        return bytes;
    }

public:
    InvertedPhysicalLayoutPlanV1(
            hir::Layout schema,
            physical_v1::LayoutKind kind,
            std::uint64_t rows,
            std::uint32_t lanes = 1,
            std::vector<std::vector<std::uint32_t>> groups = {},
            std::uint64_t max_bytes = 16u * 1024u * 1024u)
        : schema_(std::move(schema)),
          physical_(kind, checked_rows(rows), fields_for(schema_), lanes, std::move(groups),
                    checked_budget(max_bytes), checked_budget(max_bytes)) {}

    const hir::Layout& schema() const noexcept { return schema_; }
    const physical_v1::TypedPhysicalPlan& physical() const noexcept { return physical_; }
    std::uint64_t rows() const noexcept { return physical_.substrate().rows(); }
    std::uint64_t physical_bytes() const noexcept { return physical_.physical_bytes(); }
    const std::vector<physical_v1::SegmentSpec>& segments() const noexcept {
        return physical_.segments();
    }
    physical_v1::PhysicalCell cell(std::uint64_t row, std::uint32_t column) const {
        if (column >= schema_.columns())
            throw std::out_of_range("inverted physical column outside schema");
        const auto result = physical_.lower_cell_address(row, column);
        const auto expected_width = schema_.column(column).element_bytes;
        const auto& segment = physical_.segments().at(result.segment);
        if (result.relative_offset > segment.bytes ||
            expected_width > segment.bytes - result.relative_offset)
            throw std::out_of_range("typed inverted scalar escapes physical segment");
        return result;
    }
};

} // namespace oreslang::dop::mir
