#pragma once
// Specialized LLVM load/store IR emission from a compiler-checked physical
// cell receipt. This is a codegen primitive, NOT a guest-language parser,
// ownership verifier, or authorization to expose the allocation externally.
#include "oreslang/types/InvertedPhysicalAccessPermitV1.hpp"

#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>

namespace oreslang::dop::mir {

inline std::string llvm_i64_constant(std::uint64_t bits) {
    constexpr auto max_signed = static_cast<std::uint64_t>(
        std::numeric_limits<std::int64_t>::max());
    if (bits <= max_signed) return std::to_string(bits);
    const auto magnitude = (~bits) + 1u;
    return "-" + std::to_string(magnitude);
}

inline std::string emit_inverted_scalar_roundtrip_ir_v1(
        const InvertedPhysicalLayoutPlanV1& layout,
        InvertedPhysicalAccessPermitV1&& permit,
        std::uint64_t payload_bits) {
    if (layout.physical_bytes() == 0 ||
        layout.physical_bytes() > 16u * 1024u * 1024u)
        throw std::invalid_argument("LLVM scalar storage extent outside ABI v1 budget");
    const auto access = permit.consume_for(layout);
    if (access.kind != InvertedAccessKindV1::Write)
        throw std::logic_error("LLVM store requires a live matching typed-owner write permit");
    const auto invocation_row = static_cast<std::uint64_t>(access.row);
    const auto column = static_cast<std::uint32_t>(access.column);
    const auto first_cell = layout.cell(0, column);
    const auto kind = layout.schema().column(column).type;
    const std::uint64_t width = kind == InvertedScalarKind::Bool ? 1u : 8u;
    if (first_cell.absolute_offset > layout.physical_bytes() ||
        width > layout.physical_bytes() - first_cell.absolute_offset)
        throw std::out_of_range("LLVM scalar cell escapes physical allocation");
    const auto& segment = layout.segments().at(first_cell.segment);
    const auto stride = segment.stride;
    const auto storage_kind = layout.physical().substrate().layout();
    const auto lanes = layout.physical().substrate().lanes();

    std::ostringstream ir;
    ir << "; exact typed cell from compiler-owned physical plan v1\n";
    ir << "declare void @llvm.trap()\n";
    ir << "define i64 @atto_layout_roundtrip(i64 %row, i64 %expected.offset) {\nentry:\n";
    ir << "  %row.in.bounds = icmp ult i64 %row, " << access.logical_length << "\n";
    ir << "  br i1 %row.in.bounds, label %row.valid, label %row.invalid\n";
    ir << "row.invalid:\n";
    ir << "  call void @llvm.trap()\n";
    ir << "  unreachable\n";
    ir << "row.valid:\n";
    ir << "  %storage = alloca [" << layout.physical_bytes()
       << " x i8], align 8\n";
    ir << "  %base = getelementptr inbounds [" << layout.physical_bytes()
       << " x i8], ptr %storage, i64 0, i64 0\n";
    if (storage_kind == HeterogeneousLayout::AoSoA) {
        ir << "  %tile.index = udiv i64 %row, " << lanes << "\n";
        ir << "  %lane.index = urem i64 %row, " << lanes << "\n";
        ir << "  %tile.offset = mul i64 %tile.index, " << stride << "\n";
        ir << "  %lane.offset = mul i64 %lane.index, " << width << "\n";
        ir << "  %partial.offset = add i64 %tile.offset, %lane.offset\n";
        ir << "  %access.offset = add i64 %partial.offset, "
           << first_cell.absolute_offset << "\n";
    } else {
        ir << "  %row.offset = mul i64 %row, " << stride << "\n";
        ir << "  %access.offset = add i64 %row.offset, "
           << first_cell.absolute_offset << "\n";
    }
    ir << "  %offset.matches = icmp eq i64 %access.offset, %expected.offset\n";
    ir << "  br i1 %offset.matches, label %offset.valid, label %offset.invalid\n";
    ir << "offset.invalid:\n";
    ir << "  call void @llvm.trap()\n";
    ir << "  unreachable\n";
    ir << "offset.valid:\n";
    ir << "  %cell = getelementptr inbounds i8, ptr %base, i64 %access.offset\n";

    if (kind == InvertedScalarKind::I64) {
        ir << "  store i64 " << llvm_i64_constant(payload_bits)
           << ", ptr %cell, align 8\n";
        ir << "  %loaded = load i64, ptr %cell, align 8\n";
        ir << "  ret i64 %loaded\n";
    } else if (kind == InvertedScalarKind::Bool) {
        if (payload_bits > 1)
            throw std::invalid_argument("LLVM bool store requires canonical 0 or 1");
        ir << "  store i8 " << payload_bits << ", ptr %cell, align 1\n";
        ir << "  %loaded = load i8, ptr %cell, align 1\n";
        ir << "  %canonical = icmp ule i8 %loaded, 1\n";
        ir << "  br i1 %canonical, label %bool.valid, label %bool.invalid\n";
        ir << "bool.invalid:\n";
        ir << "  call void @llvm.trap()\n";
        ir << "  unreachable\n";
        ir << "bool.valid:\n";
        ir << "  %result = zext i8 %loaded to i64\n";
        ir << "  ret i64 %result\n";
    } else if (kind == InvertedScalarKind::F64) {
        static_assert(sizeof(double) == sizeof(payload_bits) &&
                      std::numeric_limits<double>::is_iec559,
                      "IEEE-754 binary64 storage required");
        // Treat f64 as its exact IEEE-754 payload. NaNs (including payloads),
        // infinities, signed zero and subnormals must survive a load/store
        // without host conversion or canonicalization.
        ir << "  store double 0x" << std::hex << std::uppercase
           << std::setw(16) << std::setfill('0') << payload_bits << std::dec
           << ", ptr %cell, align 8\n";
        ir << "  %loaded = load double, ptr %cell, align 8\n";
        // Preserve all IEEE-754 bits. fptosi would truncate fractional values
        // and cannot qualify a bit-preserving typed load/store roundtrip.
        ir << "  %loaded.bits = bitcast double %loaded to i64\n";
        ir << "  ret i64 %loaded.bits\n";
    } else {
        throw std::invalid_argument("unsupported scalar kind for LLVM load/store v1");
    }
    ir << "}\n";
    ir << "define i32 @main() {\nentry:\n";
    const auto expected_offset = invocation_row < access.logical_length
    const auto expected_offset = invocation_row < permit.logical_length()
        ? layout.cell(invocation_row, column).absolute_offset : 0u;
    ir << "  %value = call i64 @atto_layout_roundtrip(i64 " << invocation_row
       << ", i64 " << expected_offset << ")\n";
    // Compare the full loaded representation, not just a lossy low-width
    // projection. The process exit code is zero only for an exact roundtrip.
    ir << "  %expected.payload = add i64 0, " << llvm_i64_constant(payload_bits) << "\n";
    ir << "  %matches = icmp eq i64 %value, %expected.payload\n";
    ir << "  %status = select i1 %matches, i32 0, i32 1\n";
    ir << "  ret i32 %status\n";
    ir << "}\n";
    return ir.str();
}

} // namespace oreslang::dop::mir
