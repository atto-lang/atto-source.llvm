#include "oreslang/types/InvertedOwnerAbiLlvmI64.hpp"

#include <array>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
oreslang::InvertedStructDecl declaration() {
    oreslang::InvertedStructDecl d;
    d.name = "Pair";
    d.fields = {
        {"left", oreslang::InvertedScalarKind::I64, true, 0},
        {"right", oreslang::InvertedScalarKind::I64, true, 0}
    };
    return d;
}
}

int main(int argc, char** argv) {
    using namespace oreslang::dop::mir;
    const auto schema = oreslang::dop::hir::Layout::from_decl(declaration());
    oreslang::dop::hir::LinearPlan plan(schema, 4);
    plan.push(2);
    plan.write_runtime_checked(0, "left");
    plan.read_runtime_checked(0, "left");
    plan.close();
    const auto verified = Module::lower(plan);
    I64PairIrOperands operands;
    operands.rows.push_back({11, 12});
    operands.writes.push_back(42);
    const auto ir = emit_owner_abi_i64_pair_ir(verified, operands);
    if (argc == 2 && std::string(argv[1]) == "--emit") {
        std::cout << ir;
        return std::cout.good() ? 0 : 74;
    }
    if (argc != 1) throw std::invalid_argument("unknown emitter test argument");

    require(ir.find("@atto_inverted_owner_append_i64_pair_v1") != std::string::npos,
            "production Push did not lower to owner append ABI");
    require(ir.find("@atto_inverted_owner_acquire_write_v1") != std::string::npos,
            "production WriteField did not lower to owner write lease");
    require(ir.find("@atto_inverted_owner_acquire_read_v1") != std::string::npos,
            "production ReadField did not lower to owner read lease");
    require(ir.find("@atto_inverted_owner_release_v1") != std::string::npos,
            "owner leases were not explicitly released");
    require(ir.find("i64 11, i64 12, ptr") != std::string::npos &&
            ir.find("@atto_inverted_owner_validate_i64_pair_v1") != std::string::npos &&
            ir.find("store i64 11, ptr") == std::string::npos,
            "production Push did not lower as a single schema-checked transaction");
    require(ir.find("alloca [2 x i64]") == std::string::npos,
            "owner ABI lowering silently allocated shadow stack columns");
    require(ir.find("@owner.abi.field.0") != std::string::npos &&
            ir.find("c\"left\\00\"") != std::string::npos,
            "field ABI name was not emitted as a bounded NUL-terminated constant");

    // Two acquisitions: one WriteField and one ReadField. Push is atomic.
    // Each has five post-acquire guards (token, width, extent, generation, cell).
    const std::string release_call = " = call i32 @atto_inverted_owner_release_v1(i64 ";
    std::size_t cleanup_edges = 0;
    for (std::size_t pos = 0; (pos = ir.find(release_call, pos)) != std::string::npos; pos += release_call.size()) {
        const auto end = ir.find('\n', pos);
        if (end != std::string::npos && ir.compare(end + 1, 24, "  call void @llvm.trap()") == 0)
            ++cleanup_edges;
    }
    require(cleanup_edges == 10, "missing lease release on post-acquire trap edge");

    // Unsupported mutation must fail before it can return a partial module.
    oreslang::dop::hir::LinearPlan erase_plan(schema, 2);
    erase_plan.push(2);
    erase_plan.push(2);
    erase_plan.erase_swap(0);
    erase_plan.read_runtime_checked(0, "left");
    erase_plan.close();
    const auto erase_module = Module::lower(erase_plan);
    I64PairIrOperands erase_operands;
    erase_operands.rows = {{1, 2}, {3, 4}};
    bool rejected = false;
    try {
        (void)emit_owner_abi_i64_pair_ir(erase_module, erase_operands);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    require(rejected, "unsupported erase_swap was silently lowered");
    return 0;
}
