#pragma once
// One-shot access receipt minted only by the existing typed inverted
// LinearPlan after its read/write admission checks succeed.
#include "oreslang/types/InvertedPhysicalLayoutV1.hpp"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace oreslang::dop::mir {

enum class InvertedAccessKindV1 { Read, Write };

struct ConsumedInvertedAccessV1 final {
    std::size_t row;
    std::size_t logical_length;
    std::size_t column;
    InvertedAccessKindV1 kind;
};

// The issuing LinearPlan must outlive this move-only receipt. Any later owner
// operation, close, or logical-length change invalidates the receipt before
// code generation; callers must not retain it across owner mutation.
class InvertedPhysicalAccessPermitV1 final {
    const hir::LinearPlan* owner_;
    std::string nominal_name_;
    std::string field_name_;
    std::size_t column_;
    std::size_t row_;
    std::size_t logical_length_;
    std::size_t operation_count_;
    InvertedAccessKindV1 kind_;

    InvertedPhysicalAccessPermitV1(
            const hir::LinearPlan& owner, std::string nominal_name,
            std::string field_name, std::size_t column, std::size_t row,
            std::size_t logical_length, std::size_t operation_count,
            InvertedAccessKindV1 kind)
        : owner_(&owner), nominal_name_(std::move(nominal_name)),
          field_name_(std::move(field_name)), column_(column), row_(row),
          logical_length_(logical_length), operation_count_(operation_count), kind_(kind) {}

public:
    InvertedPhysicalAccessPermitV1(const InvertedPhysicalAccessPermitV1&) = delete;
    InvertedPhysicalAccessPermitV1& operator=(const InvertedPhysicalAccessPermitV1&) = delete;
    InvertedPhysicalAccessPermitV1(InvertedPhysicalAccessPermitV1&& other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)),
          nominal_name_(std::move(other.nominal_name_)),
          field_name_(std::move(other.field_name_)),
          column_(other.column_), row_(other.row_),
          logical_length_(other.logical_length_),
          operation_count_(other.operation_count_), kind_(other.kind_) {}

    InvertedPhysicalAccessPermitV1& operator=(InvertedPhysicalAccessPermitV1&& other) noexcept {
        if (this != &other) {
            owner_ = std::exchange(other.owner_, nullptr);
            nominal_name_ = std::move(other.nominal_name_);
            field_name_ = std::move(other.field_name_);
            column_ = other.column_;
            row_ = other.row_;
            logical_length_ = other.logical_length_;
            operation_count_ = other.operation_count_;
            kind_ = other.kind_;
        }
        return *this;
    }

    static InvertedPhysicalAccessPermitV1 issue(
            hir::LinearPlan& owner, std::string_view field, std::uint64_t row,
            InvertedAccessKindV1 kind) {
        if (owner.closed())
            throw std::logic_error("cannot authorize access from a closed inverted owner");
        if (row > static_cast<std::uint64_t>(static_cast<std::size_t>(-1)))
            throw std::out_of_range("inverted row does not fit host index type");
        const auto column = owner.layout().field_index(field);
        if (column >= owner.layout().columns())
            throw std::out_of_range("inverted field outside typed owner schema");
        if (owner.length() == 0)
            throw std::out_of_range("cannot authorize memory access on an empty inverted owner");
        const auto logical_length = owner.length();
        const auto before = owner.operations().size();
        if (kind == InvertedAccessKindV1::Read)
            (void)owner.read_runtime_checked(static_cast<std::size_t>(row), field);
        else
            (void)owner.write_runtime_checked(static_cast<std::size_t>(row), field);

        const auto& operations = owner.operations();
        if (operations.size() != before + 1)
            throw std::logic_error("inverted owner did not append one access operation");
        const auto& operation = operations.back();
        const auto expected_kind = kind == InvertedAccessKindV1::Read
            ? hir::OpKind::ReadField : hir::OpKind::WriteField;
        if (operation.kind != expected_kind || operation.column != column ||
            operation.index != static_cast<std::size_t>(row))
            throw std::logic_error("inverted owner access receipt does not match admitted operation");
        return InvertedPhysicalAccessPermitV1(
            owner, owner.layout().name(), std::string(field), column,
            static_cast<std::size_t>(row), logical_length, operations.size(), kind);
    }

    std::size_t row() const noexcept { return row_; }
    std::size_t logical_length() const noexcept { return logical_length_; }
    std::size_t column() const noexcept { return column_; }
    InvertedAccessKindV1 kind() const noexcept { return kind_; }
    std::string_view field() const noexcept { return field_name_; }

    ConsumedInvertedAccessV1 consume_for(const InvertedPhysicalLayoutPlanV1& physical) {
        if (!valid_for(physical))
            throw std::logic_error("LLVM access permit is stale, moved-from, or mismatched");
        const ConsumedInvertedAccessV1 result{row_, logical_length_, column_, kind_};
        owner_ = nullptr;
        return result;
    }

    bool valid_for(const InvertedPhysicalLayoutPlanV1& physical) const noexcept {
        if (!owner_ || owner_->closed() ||
            owner_->operations().size() != operation_count_ ||
            owner_->layout().name() != nominal_name_ ||
            owner_->length() != logical_length_ ||
            owner_->capacity() != physical.rows() ||
            logical_length_ > physical.rows() ||
            physical.schema().name() != nominal_name_ ||
            column_ >= owner_->layout().columns() ||
            column_ >= physical.schema().columns() ||
            owner_->layout().columns() != physical.schema().columns())
            return false;
        for (std::size_t i = 0; i < owner_->layout().columns(); ++i) {
            const auto& owner_column = owner_->layout().column(i);
            const auto& physical_column = physical.schema().column(i);
            if (owner_column.name != physical_column.name ||
                owner_column.type != physical_column.type ||
                owner_column.element_bytes != physical_column.element_bytes ||
                owner_column.mutable_field != physical_column.mutable_field)
                return false;
        }
        if (owner_->layout().column(column_).name != field_name_)
            return false;
        const auto& operation = owner_->operations().back();
        const auto expected_kind = kind_ == InvertedAccessKindV1::Read
            ? hir::OpKind::ReadField : hir::OpKind::WriteField;
        return operation.kind == expected_kind &&
            operation.column == column_ && operation.index == row_;
    }
};

} // namespace oreslang::dop::mir
