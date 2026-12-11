#pragma once
// Verified-MIR -> LLVM IR using the owner-backed runtime lease ABI.
// Restricted v1 supports Push, WriteField, ReadField and terminal Close for
// two-i64 schemas. EraseSwap, snapshots, escaping loans and suspension are
// rejected before any IR is returned.
#include "oreslang/types/InvertedPhysicalOwnerLeaseAbiV1.hpp"
#include "oreslang/types/InvertedTypedMir.hpp"
#include "oreslang/types/InvertedMirLlvmI64.hpp"

#include <array>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>

namespace oreslang::dop::mir {

class OwnerAbiI64LlvmEmitter final {
    unsigned next_ = 0;
    std::string code_;

    std::string temp() { return "%owner.abi." + std::to_string(++next_); }
    std::string label(const char* stem) {
        return std::string("owner.abi.") + stem + "." + std::to_string(++next_);
    }
    void emit(const std::string& instruction) { code_ += "  " + instruction + "\n"; }
    static std::string llvm_i64(std::int64_t value) { return std::to_string(value); }

    void require_i1(const std::string& condition, const char* reason,
                    const std::string& live_token = {}) {
        const auto ok = label("ok");
        const auto fail = label("fail");
        emit("br i1 " + condition + ", label %" + ok + ", label %" + fail);
        code_ += fail + ":\n";
        // A successful acquire owns a lease even when later metadata is invalid.
        // Release before the terminal trap; never resume or touch the cell.
        if (!live_token.empty()) {
            const auto cleanup_status = temp();
            emit(cleanup_status + " = call i32 @atto_inverted_owner_release_v1(i64 " + live_token + ")");
        }
        emit("call void @llvm.trap()");
        emit("unreachable");
        code_ += ok + ":\n";
        (void)reason;
    }
    void require_status(const std::string& status) {
        const auto good = temp();
        emit(good + " = icmp eq i32 " + status + ", 0");
        require_i1(good, "owner ABI status");
    }
    void require_metadata(const std::string& width_slot,
                          const std::string& extent_slot,
                          const std::string& actual_generation_slot,
                          const std::string& generation_slot,
                          const std::string& live_token) {
        const auto width = temp();
        emit(width + " = load i64, ptr " + width_slot + ", align 8");
        const auto width_ok = temp();
        emit(width_ok + " = icmp eq i64 " + width + ", 8");
        require_i1(width_ok, "i64 cell width", live_token);
        const auto extent = temp();
        emit(extent + " = load i64, ptr " + extent_slot + ", align 8");
        const auto extent_ok = temp();
        emit(extent_ok + " = icmp uge i64 " + extent + ", 8");
        require_i1(extent_ok, "owner allocation extent", live_token);
        const auto actual = temp();
        emit(actual + " = load i64, ptr " + actual_generation_slot + ", align 8");
        const auto expected = temp();
        emit(expected + " = load i64, ptr " + generation_slot + ", align 8");
        const auto generation_ok = temp();
        emit(generation_ok + " = icmp eq i64 " + actual + ", " + expected);
        require_i1(generation_ok, "owner generation", live_token);
    }
    static std::string llvm_bytes(const std::string& value) {
        std::ostringstream out;
        for (unsigned char byte : value) {
            if (byte >= 0x20 && byte <= 0x7e && byte != '"' && byte != '\\')
                out << static_cast<char>(byte);
            else
                out << '\\' << std::uppercase << std::hex << std::setw(2)
                    << std::setfill('0') << static_cast<unsigned>(byte)
                    << std::dec;
        }
        out << "\\00";
        return out.str();
    }

    std::string acquire_cell(std::size_t column, std::size_t row,
                             const std::string& generation_slot, bool write) {
        const auto token_slot = temp();
        const auto cell_slot = temp();
        const auto width_slot = temp();
        const auto extent_slot = temp();
        const auto actual_generation_slot = temp();
        emit(token_slot + " = alloca i64, align 8");
        emit(cell_slot + " = alloca ptr, align 8");
        emit(width_slot + " = alloca i64, align 8");
        emit(extent_slot + " = alloca i64, align 8");
        emit(actual_generation_slot + " = alloca i64, align 8");
        emit("store i64 0, ptr " + token_slot + ", align 8");
        emit("store ptr null, ptr " + cell_slot + ", align 8");
        emit("store i64 0, ptr " + width_slot + ", align 8");
        emit("store i64 0, ptr " + extent_slot + ", align 8");
        emit("store i64 0, ptr " + actual_generation_slot + ", align 8");
        const auto generation = temp();
        emit(generation + " = load i64, ptr " + generation_slot + ", align 8");
        const auto status = temp();
        const std::string function = write
            ? "@atto_inverted_owner_acquire_write_v1"
            : "@atto_inverted_owner_acquire_read_v1";
        emit(status + " = call i32 " + function + "(i64 %owner, i64 " +
             std::to_string(row) + ", ptr @owner.abi.field." +
             std::to_string(column) + ", i64 " + generation + ", ptr " +
             token_slot + ", ptr " + cell_slot + ", ptr " + width_slot +
             ", ptr " + extent_slot + ", ptr " + actual_generation_slot + ")");
        require_status(status);
        const auto token = temp();
        emit(token + " = load i64, ptr " + token_slot + ", align 8");
        const auto token_ok = temp();
        emit(token_ok + " = icmp ne i64 " + token + ", 0");
        require_i1(token_ok, "nonzero lease token", token);
        require_metadata(width_slot, extent_slot, actual_generation_slot, generation_slot, token);
        const auto cell = temp();
        emit(cell + " = load ptr, ptr " + cell_slot + ", align 8");
        const auto cell_ok = temp();
        emit(cell_ok + " = icmp ne ptr " + cell + ", null");
        require_i1(cell_ok, "nonnull cell", token);
        return cell + "|" + token;
    }
    void release_cell(const std::string& token) {
        const auto status = temp();
        emit(status + " = call i32 @atto_inverted_owner_release_v1(i64 " + token + ")");
        require_status(status);
    }

public:
    std::string build(const Module& module, const I64PairIrOperands& operands) {
        next_ = 0;
        code_.clear();
        if (module.layout().columns() != 2 ||
            module.layout().column(0).type != InvertedScalarKind::I64 ||
            module.layout().column(1).type != InvertedScalarKind::I64)
            throw std::invalid_argument("owner ABI LLVM requires a two-i64 schema");
        if (module.capacity() == 0 || module.capacity() > 256)
            throw std::invalid_argument("owner ABI LLVM capacity outside 1..256");
        const auto& actions = module.instructions();
        if (actions.size() < 3 || actions.back().kind != OpKind::Close ||
            actions[actions.size() - 2].kind != OpKind::ReadField)
            throw std::logic_error("owner ABI LLVM requires terminal read and close");
        // Reject every operation this first owner-backed lowering cannot
        // faithfully express. Never silently fall back to stack-local arrays.
        for (const auto& op : actions) {
            if (op.kind == OpKind::EraseSwap)
                throw std::logic_error("owner ABI LLVM erase_swap lowering not implemented");
            if (op.kind == OpKind::Snapshot)
                throw std::logic_error("owner ABI LLVM snapshot lowering not implemented");
            if (op.kind == OpKind::BorrowRead || op.kind == OpKind::BorrowWrite ||
                op.kind == OpKind::ReleaseRead || op.kind == OpKind::ReleaseWrite ||
                op.kind == OpKind::Suspend)
                throw std::logic_error("owner ABI LLVM escaping or suspension loan unsupported");
        }

        std::size_t push_count = 0, write_count = 0;
        for (const auto& op : actions) {
            if (op.kind == OpKind::Push) ++push_count;
            if (op.kind == OpKind::WriteField) ++write_count;
        }
        if (push_count != operands.rows.size() || write_count != operands.writes.size())
            throw std::invalid_argument("owner ABI LLVM operand cardinality mismatch");

        code_ = "; verified MIR -> owner-backed LLVM lease ABI v1\n";
        code_ += "declare void @llvm.trap()\n";
        code_ += "declare i32 @atto_inverted_owner_validate_i64_pair_v1(i64, i64, ptr, ptr, ptr, i32, i64)\n";
        code_ += "declare i32 @atto_inverted_owner_append_i64_pair_v1(i64, i64, i64, i64, i64, ptr, ptr)\n";
        code_ += "declare i32 @atto_inverted_owner_acquire_read_v1(i64, i64, ptr, i64, ptr, ptr, ptr, ptr, ptr)\n";
        code_ += "declare i32 @atto_inverted_owner_acquire_write_v1(i64, i64, ptr, i64, ptr, ptr, ptr, ptr, ptr)\n";
        code_ += "declare i32 @atto_inverted_owner_release_v1(i64)\n";
        for (std::size_t column = 0; column < 2; ++column) {
            const auto& name = module.layout().column(column).name;
            if (name.empty() || name.size() >= 64 || name.find('\0') != std::string::npos)
                throw std::invalid_argument("owner ABI field name outside bounded C ABI");
            code_ += "@owner.abi.field." + std::to_string(column) +
                " = private unnamed_addr constant [" + std::to_string(name.size() + 1) +
                " x i8] c\"" + llvm_bytes(name) + "\", align 1\n";
        }
        const auto& nominal = module.layout().name();
        if (nominal.empty() || nominal.size() >= 64 || nominal.find('\0') != std::string::npos)
            throw std::invalid_argument("owner ABI nominal name outside bounded C ABI");
        code_ += "@owner.abi.nominal = private unnamed_addr constant [" +
            std::to_string(nominal.size()+1) + " x i8] c\"" + llvm_bytes(nominal) + "\", align 1\n";
        const auto flags = (module.layout().column(0).mutable_field ? 1u : 0u) |
            (module.layout().column(1).mutable_field ? 2u : 0u) |
            (module.layout().exported() ? 4u : 0u);
        code_ += "define i64 @atto_owner_backed_main(i64 %owner, i64 %initial.generation) {\nentry:\n";
        const auto schema_status = temp();
        emit(schema_status + " = call i32 @atto_inverted_owner_validate_i64_pair_v1(i64 %owner, i64 %initial.generation, ptr @owner.abi.nominal, ptr @owner.abi.field.0, ptr @owner.abi.field.1, i32 " +
             std::to_string(flags) + ", i64 " + std::to_string(module.capacity()) + ")");
        require_status(schema_status);
        emit("%owner.abi.generation = alloca i64, align 8");
        emit("store i64 %initial.generation, ptr %owner.abi.generation, align 8");
        std::size_t push_index = 0, write_index = 0;
        std::string last_read = "0";
        for (const auto& op : actions) {
            switch (op.kind) {
                case OpKind::Allocate:
                case OpKind::Close:
                    break;
                case OpKind::Push: {
                    const auto row_slot = temp(), next_generation_slot = temp();
                    emit(row_slot + " = alloca i64, align 8");
                    emit(next_generation_slot + " = alloca i64, align 8");
                    emit("store i64 0, ptr " + row_slot + ", align 8");
                    emit("store i64 0, ptr " + next_generation_slot + ", align 8");
                    const auto generation = temp();
                    emit(generation + " = load i64, ptr %owner.abi.generation, align 8");
                    const auto status = temp();
                    const auto& row_values = operands.rows[push_index++];
                    emit(status + " = call i32 @atto_inverted_owner_append_i64_pair_v1(i64 %owner, i64 " +
                         generation + ", i64 " + std::to_string(op.index) + ", i64 " +
                         llvm_i64(row_values[0]) + ", i64 " + llvm_i64(row_values[1]) +
                         ", ptr " + row_slot + ", ptr " + next_generation_slot + ")");
                    require_status(status);
                    const auto row = temp();
                    emit(row + " = load i64, ptr " + row_slot + ", align 8");
                    const auto row_ok = temp();
                    emit(row_ok + " = icmp eq i64 " + row + ", " + std::to_string(op.index));
                    require_i1(row_ok, "owner append row index");
                    const auto next_generation = temp();
                    emit(next_generation + " = load i64, ptr " + next_generation_slot + ", align 8");
                    emit("store i64 " + next_generation + ", ptr %owner.abi.generation, align 8");
                    break;
                }
                case OpKind::WriteField: {
                    const auto pair = acquire_cell(op.column, op.index, "%owner.abi.generation", true);
                    const auto split = pair.find('|');
                    const auto cell = pair.substr(0, split), token = pair.substr(split + 1);
                    emit("store i64 " + llvm_i64(operands.writes[write_index++]) +
                         ", ptr " + cell + ", align 8");
                    release_cell(token);
                    break;
                }
                case OpKind::ReadField: {
                    const auto pair = acquire_cell(op.column, op.index, "%owner.abi.generation", false);
                    const auto split = pair.find('|');
                    const auto cell = pair.substr(0, split), token = pair.substr(split + 1);
                    last_read = temp();
                    emit(last_read + " = load i64, ptr " + cell + ", align 8");
                    release_cell(token);
                    break;
                }
                default:
                    throw std::logic_error("unsupported MIR opcode in owner ABI LLVM emitter");
            }
        }
        emit("ret i64 " + last_read);
        code_ += "}\n";
        return code_;
    }
};

inline std::string emit_owner_abi_i64_pair_ir(const Module& verified,
                                               const I64PairIrOperands& operands) {
    return OwnerAbiI64LlvmEmitter().build(verified, operands);
}

} // namespace oreslang::dop::mir
