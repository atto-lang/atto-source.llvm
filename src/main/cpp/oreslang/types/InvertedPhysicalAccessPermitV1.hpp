#pragma once
// One-shot access receipt minted only by the existing typed inverted
// LinearPlan after its read/write admission checks succeed.
#include "oreslang/types/InvertedPhysicalLayoutV1.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oreslang::dop::mir {

enum class InvertedAccessKindV1 { Read, Write };

struct ConsumedInvertedAccessV1 final {
    std::size_t row;
    std::size_t logical_length;
    std::size_t column;
    InvertedAccessKindV1 kind;
};

// A compiler-thread-confined, move-only receipt. Destruction of the issuer
// or any later admitted operation invalidates it before code generation.
// The witness is not synchronization for concurrent mutation of LinearPlan.
// The issuing LinearPlan must outlive this move-only receipt. Any later owner
// operation, close, or logical-length change invalidates the receipt before
// code generation; callers must not retain it across owner mutation.
class InvertedPhysicalAccessPermitV1 final {
    std::weak_ptr<const hir::LinearPlanLifetimeV1> lifetime_;
    std::vector<hir::Column> schema_columns_;
    std::size_t capacity_;
    bool exported_;
    std::string nominal_name_;
    std::string field_name_;
    std::size_t column_;
    std::size_t row_;
    std::size_t logical_length_;
    std::size_t operation_count_;
    InvertedAccessKindV1 kind_;

    InvertedPhysicalAccessPermitV1(
            std::weak_ptr<const hir::LinearPlanLifetimeV1> lifetime,
            const hir::Layout& schema, std::size_t capacity,
            std::string field_name, std::size_t column, std::size_t row,
            std::size_t logical_length, std::size_t operation_count,
            InvertedAccessKindV1 kind)
        : lifetime_(std::move(lifetime)), capacity_(capacity), exported_(schema.exported()),
        : lifetime_(std::move(lifetime)), capacity_(capacity),
          nominal_name_(schema.name()), field_name_(std::move(field_name)),
          column_(column), row_(row), logical_length_(logical_length),
          operation_count_(operation_count), kind_(kind) {
        schema_columns_.reserve(schema.columns());
        for (std::size_t i = 0; i < schema.columns(); ++i)
            schema_columns_.push_back(schema.column(i));
    }

public:
    InvertedPhysicalAccessPermitV1(const InvertedPhysicalAccessPermitV1&) = delete;
    InvertedPhysicalAccessPermitV1& operator=(const InvertedPhysicalAccessPermitV1&) = delete;
    InvertedPhysicalAccessPermitV1(InvertedPhysicalAccessPermitV1&& other) noexcept
        : lifetime_(std::move(other.lifetime_)),
          schema_columns_(std::move(other.schema_columns_)), capacity_(other.capacity_), exported_(other.exported_),
          schema_columns_(std::move(other.schema_columns_)), capacity_(other.capacity_),
          nominal_name_(std::move(other.nominal_name_)),
          field_name_(std::move(other.field_name_)),
          column_(other.column_), row_(other.row_),
          logical_length_(other.logical_length_),
          operation_count_(other.operation_count_), kind_(other.kind_) {}

    InvertedPhysicalAccessPermitV1& operator=(InvertedPhysicalAccessPermitV1&& other) noexcept {
        if (this != &other) {
            lifetime_ = std::move(other.lifetime_);
            schema_columns_ = std::move(other.schema_columns_);
            capacity_ = other.capacity_;
            exported_ = other.exported_;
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
            owner.lifetime_witness(), owner.layout(), owner.capacity(),
            std::string(field), column, static_cast<std::size_t>(row),
            logical_length, owner.revision(), kind);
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
        lifetime_.reset();
        schema_columns_.clear();
        return result;
    }

    bool valid_for(const InvertedPhysicalLayoutPlanV1& physical) const noexcept {
        // The weak witness expires when the issuing LinearPlan is destroyed.
        // Validation deliberately never dereferences a plan pointer.
        const auto lifetime = lifetime_.lock();
        if (!lifetime ||
            lifetime->revision.load(std::memory_order_acquire) != operation_count_ ||
            capacity_ != physical.rows() ||
            logical_length_ > physical.rows() ||
            physical.schema().name() != nominal_name_ ||
            physical.schema().exported() != exported_ ||
            column_ >= schema_columns_.size() ||
            column_ >= physical.schema().columns() ||
            schema_columns_.size() != physical.schema().columns())
            return false;
        for (std::size_t i = 0; i < schema_columns_.size(); ++i) {
            const auto& owner_column = schema_columns_[i];
            const auto& physical_column = physical.schema().column(i);
            if (owner_column.name != physical_column.name ||
                owner_column.type != physical_column.type ||
                owner_column.element_bytes != physical_column.element_bytes ||
                owner_column.mutable_field != physical_column.mutable_field)
                return false;
        }
        return schema_columns_[column_].name == field_name_;
    }
};

} // namespace oreslang::dop::mir
