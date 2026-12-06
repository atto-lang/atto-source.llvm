#pragma once
// Specialized LLVM load/store IR emission from a compiler-checked physical
// cell receipt. This is a codegen primitive, NOT a guest-language parser,
// ownership verifier, or authorization to expose the allocation externally.
#include "oreslang/types/InvertedPhysicalLayoutV1.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>

namespace oreslang::dop::mir {

inline std::string emit_inverted_scalar_roundtrip_ir_v1(
        const InvertedPhysicalLayoutPlanV1& layout,
        std::uint64_t row,
        std::uint32_t column,
        std::uint64_t payload_bits) {
    if (layout.physical_bytes() == 0 ||
        layout.physical_bytes() > physical_v1::PhysicalLayoutPlanV1::kMaxBytes)
        throw std::invalid_argument("LLVM scalar storage extent outside ABI v1 budget");
    const auto cell = layout.cell(row, column);
    const auto kind = layout.schema().column(column).type;
    const std::uint64_t width = kind == InvertedScalarKind::Bool ? 1u : 8u;
    if (cell.absolute_offset > layout.physical_bytes() ||
        width > layout.physical_bytes() - cell.absolute_offset)
        throw std::out_of_range("LLVM scalar cell escapes physical allocation");

    std::ostringstream ir;
    ir << "; exact typed cell from compiler-owned physical plan v1\n";
    if (kind == InvertedScalarKind::Bool) ir << "declare void @llvm.trap()\n";
    ir << "define i64 @atto_layout_roundtrip() {\nentry:\n";
    ir << "  %storage = alloca [" << layout.physical_bytes()
       << " x i8], align 8\n";
    ir << "  %base = getelementptr inbounds [" << layout.physical_bytes()
       << " x i8], ptr %storage, i64 0, i64 0\n";
    ir << "  %cell = getelementptr inbounds i8, ptr %base, i64 "
       << cell.absolute_offset << "\n";

    if (kind == InvertedScalarKind::I64) {
        ir << "  store i64 " << static_cast<std::int64_t>(payload_bits)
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
        double value = 0.0;
        static_assert(sizeof(value) == sizeof(payload_bits), "binary64 storage required");
        std::memcpy(&value, &payload_bits, sizeof(value));
        if (!std::isfinite(value) || value < -127.0 || value > 127.0)
            throw std::invalid_argument("LLVM f64 test store requires finite bounded payload");
        ir << "  store double 0x" << std::hex << std::uppercase
           << std::setw(16) << std::setfill('0') << payload_bits << std::dec
           << ", ptr %cell, align 8\n";
        ir << "  %loaded = load double, ptr %cell, align 8\n";
        ir << "  %result = fptosi double %loaded to i64\n";
        ir << "  ret i64 %result\n";
    } else {
        throw std::invalid_argument("unsupported scalar kind for LLVM load/store v1");
    }
    ir << "}\n";
    return ir.str();
}

} // namespace oreslang::dop::mir
