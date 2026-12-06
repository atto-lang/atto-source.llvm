#pragma once
// Native LLVM lowering for the bounded, parser-admitted heterogeneous
// inverted source slice. It consumes only a fully verified typed MIR module
// plus typed literal operands; no raw source AST is accepted here.
#include "oreslang/types/InvertedPhysicalLayoutV1.hpp"
#include "oreslang/types/InvertedTypedMir.hpp"

#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#include <utility>

namespace oreslang::dop::mir {

inline std::string inverted_llvm_i64_constant_v1(std::uint64_t bits) {
    const auto max_signed = static_cast<std::uint64_t>(
        std::numeric_limits<std::int64_t>::max());
    if (bits <= max_signed) return std::to_string(bits);
    const auto magnitude = (~bits) + 1u;
    return "-" + std::to_string(magnitude);
}

inline std::string inverted_llvm_f64_constant_v1(std::uint64_t bits) {
    std::ostringstream out;
    out << "0x" << std::hex << std::uppercase << std::setw(16)
        << std::setfill('0') << bits;
    return out.str();
}

inline std::string emit_inverted_typed_source_native_ir_v1(
        const VerifiedInvertedSourceTyped& source,
        physical_v1::LayoutKind layout_kind = physical_v1::LayoutKind::soa,
        std::uint32_t lanes = 4,
        std::vector<std::vector<std::uint32_t>> groups = {}) {
    if (!source.mir)
        throw std::invalid_argument("typed inverted native emitter requires verified MIR");
    const auto& module = *source.mir;
    const auto& schema = module.layout();
    const auto rows = module.capacity();
    if (rows == 0 || rows > 256 || schema.columns() == 0 ||
            schema.columns() > 64 || source.rows.size() > rows ||
            module.instructions().empty() ||
            module.instructions().back().kind != OpKind::Close)
        throw std::invalid_argument("typed inverted native emitter budget/terminal-close check failed");
    for (const auto& row : source.rows) {
        if (row.size() != schema.columns())
            throw std::invalid_argument("typed inverted native row arity mismatch");
        for (std::size_t column = 0; column < row.size(); ++column) {
            if (row[column].type != schema.column(column).type ||
                    (row[column].type == InvertedScalarKind::Bool && row[column].bits > 1))
                throw std::invalid_argument("typed inverted native row payload/schema mismatch");
        }
    }
    for (const auto& write : source.writes) {
        if (write.row >= source.rows.size() || write.column >= schema.columns() ||
                write.value.type != schema.column(write.column).type ||
                (write.value.type == InvertedScalarKind::Bool && write.value.bits > 1))
            throw std::invalid_argument("typed inverted native write payload/schema mismatch");
    }
    InvertedPhysicalLayoutPlanV1 physical(schema, layout_kind, rows, lanes, std::move(groups));

    std::vector<std::vector<InvertedScalarLiteral>> expected = source.rows;
    std::size_t write_cursor = 0;
    std::size_t pushed = 0;
    std::string result_value;
    std::ostringstream ir;
    ir << "; production parsed typed inverted source -> verified MIR -> LLVM v1\n";
    ir << "declare void @llvm.trap()\n";
    ir << "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)\n";
    ir << "define i32 @main() {\nentry:\n";
    ir << "  %storage = alloca [" << physical.physical_bytes() << " x i8], align 8\n";
    ir << "  %base = getelementptr inbounds [" << physical.physical_bytes()
       << " x i8], ptr %storage, i64 0, i64 0\n";
    ir << "  %length = alloca i64, align 8\n";
    ir << "  store i64 0, ptr %length, align 8\n";
    ir << "  %owner.alive = alloca i1, align 1\n";
    ir << "  store i1 true, ptr %owner.alive, align 1\n";

    auto emit_trap_guard = [&](const std::string& condition, const std::string& label) {
        ir << "  br i1 " << condition << ", label %" << label
           << ".ok, label %" << label << ".trap\n";
        ir << label << ".trap:\n";
        ir << "  call void @llvm.trap()\n";
        ir << "  unreachable\n";
        ir << label << ".ok:\n";
    };
    auto cell_address = [&](std::size_t row, std::size_t column) {
        const auto cell = physical.cell(row, static_cast<std::uint32_t>(column));
        return cell.absolute_offset;
    };
    std::size_t store_sequence = 0;
    auto store_literal = [&](std::size_t row, std::size_t column,
                             const InvertedScalarLiteral& value) {
        const auto& field = schema.column(column);
        if (value.type != field.type)
            throw std::logic_error("typed MIR payload/schema mismatch at LLVM store");
        const auto offset = cell_address(row, column);
        const auto pointer = "%store.cell." + std::to_string(store_sequence++);
        ir << "  " << pointer
           << " = getelementptr inbounds i8, ptr %base, i64 " << offset << "\n";
        switch (field.type) {
            case InvertedScalarKind::I64:
                ir << "  store i64 " << inverted_llvm_i64_constant_v1(value.bits)
                   << ", ptr " << pointer
                   << ", align 8\n";
                break;
            case InvertedScalarKind::Bool:
                if (value.bits > 1)
                    throw std::logic_error("noncanonical bool in verified typed MIR");
                ir << "  store i8 " << value.bits << ", ptr %cell."
                   << row << "." << column << ", align 1\n";
                break;
            case InvertedScalarKind::F64:
                ir << "  store double " << inverted_llvm_f64_constant_v1(value.bits)
                   << ", ptr %cell." << row << "." << column
                   << ", align 8\n";
                break;
            default:
                throw std::logic_error("unsupported scalar kind in typed LLVM store");
        }
    };
    auto verify_stored_bits = [&](std::size_t row, std::size_t column,
                                  const InvertedScalarLiteral& value) {
        const auto& field = schema.column(column);
        const auto offset = cell_address(row, column);
        ir << "  %check.cell." << row << "." << column
           << " = getelementptr inbounds i8, ptr %base, i64 " << offset << "\n";
        std::string loaded;
        switch (field.type) {
            case InvertedScalarKind::I64:
                ir << "  %check.i64." << row << "." << column << " = load i64, ptr %check.cell."
                   << row << "." << column << ", align 8\n";
                loaded = "%check.i64." + std::to_string(row) + "." + std::to_string(column);
                break;
            case InvertedScalarKind::Bool:
                ir << "  %check.bool." << row << "." << column << " = load i8, ptr %check.cell."
                   << row << "." << column << ", align 1\n";
                ir << "  %check.bool.ext." << row << "." << column
                   << " = zext i8 %check.bool." << row << "." << column << " to i64\n";
                loaded = "%check.bool.ext." + std::to_string(row) + "." + std::to_string(column);
                break;
            case InvertedScalarKind::F64:
                ir << "  %check.f64." << row << "." << column << " = load double, ptr %check.cell."
                   << row << "." << column << ", align 8\n";
                ir << "  %check.bits." << row << "." << column << " = bitcast double %check.f64."
                   << row << "." << column << " to i64\n";
                loaded = "%check.bits." + std::to_string(row) + "." + std::to_string(column);
                break;
            default:
                throw std::logic_error("unsupported scalar kind in typed LLVM load");
        }
        const auto expected_name = "%expected." + std::to_string(row) + "." + std::to_string(column);
        ir << "  " << expected_name << " = add i64 0, "
           << inverted_llvm_i64_constant_v1(value.bits) << "\n";
        const auto cmp_name = "%matches." + std::to_string(row) + "." + std::to_string(column);
        ir << "  " << cmp_name << " = icmp eq i64 " << loaded << ", "
           << expected_name << "\n";
        emit_trap_guard(cmp_name, "payload." + std::to_string(row) + "." + std::to_string(column));
    };

    for (const auto& op : module.instructions()) {
        switch (op.kind) {
            case OpKind::Allocate:
                break;
            case OpKind::Push: {
                if (pushed >= source.rows.size() || op.index != pushed)
                    throw std::logic_error("typed MIR push operand/order mismatch");
                const auto current = "%length.push." + std::to_string(pushed);
                const auto room = "%room.push." + std::to_string(pushed);
                ir << "  " << current << " = load i64, ptr %length, align 8\n";
                ir << "  " << room << " = icmp ult i64 " << current << ", " << rows << "\n";
                emit_trap_guard(room, "push." + std::to_string(pushed));
                for (std::size_t column = 0; column < schema.columns(); ++column)
                    store_literal(pushed, column, source.rows[pushed][column]);
                ir << "  store i64 " << (pushed + 1) << ", ptr %length, align 8\n";
                ++pushed;
                break;
            }
            case OpKind::WriteField: {
                if (write_cursor >= source.writes.size())
                    throw std::logic_error("typed MIR write operand missing");
                const auto& operand = source.writes[write_cursor++];
                if (operand.row != op.index || operand.column != op.column ||
                        operand.row >= expected.size())
                    throw std::logic_error("typed MIR write operand/order mismatch");
                const auto loaded_length = "%length.value." + std::to_string(write_cursor);
                ir << "  " << loaded_length << " = load i64, ptr %length, align 8\n";
                // Re-emit the guard after defining its length operand.
                const auto valid = "%valid.write." + std::to_string(write_cursor);
                ir << "  " << valid << " = icmp ult i64 " << op.index
                   << ", " << loaded_length << "\n";
                emit_trap_guard(valid, "write." + std::to_string(write_cursor));
                store_literal(operand.row, operand.column, operand.value);
                expected[operand.row][operand.column] = operand.value;
                break;
            }
            case OpKind::ReadField: {
                const auto length_name = "%length.read";
                ir << "  " << length_name << " = load i64, ptr %length, align 8\n";
                const auto valid = "%valid.read";
                ir << "  " << valid << " = icmp ult i64 " << op.index
                   << ", " << length_name << "\n";
                emit_trap_guard(valid, "read");
                for (std::size_t row = 0; row < expected.size(); ++row)
                    for (std::size_t column = 0; column < schema.columns(); ++column)
                        verify_stored_bits(row, column, expected[row][column]);
                const auto offset = cell_address(op.index, op.column);
                const auto pointer = "%result.cell";
                ir << "  " << pointer << " = getelementptr inbounds i8, ptr %base, i64 "
                   << offset << "\n";
                result_value = "%result.value";
                ir << "  " << result_value << " = load i64, ptr " << pointer << ", align 8\n";
                break;
            }
            case OpKind::Close:
                ir << "  store volatile i1 false, ptr %owner.alive, align 1\n";
                ir << "  call void @llvm.memset.p0.i64(ptr %base, i8 0, i64 "
                   << physical.physical_bytes() << ", i1 true)\n";
                ir << "  store volatile i64 0, ptr %length, align 8\n";
                break;
            case OpKind::EraseSwap:
            case OpKind::Snapshot:
            case OpKind::BorrowRead:
            case OpKind::BorrowWrite:
            case OpKind::ReleaseRead:
            case OpKind::ReleaseWrite:
                throw std::logic_error("typed source LLVM v1 does not yet lower erase, snapshot or escaping loans");
            case OpKind::Suspend:
                throw std::logic_error("typed source LLVM v1 owner cannot cross suspension");
            default:
                throw std::logic_error("unknown typed MIR operation in LLVM emitter");
        }
    }
    if (pushed != source.rows.size() || write_cursor != source.writes.size() ||
            result_value.empty())
        throw std::logic_error("typed MIR source operands were not fully consumed");
    const auto result = "%result.i32";
    ir << "  " << result << " = trunc i64 " << result_value << " to i32\n";
    ir << "  ret i32 " << result << "\n";
    ir << "}\n";
    return ir.str();
}

} // namespace oreslang::dop::mir
