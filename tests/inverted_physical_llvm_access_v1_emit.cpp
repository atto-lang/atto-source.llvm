// Emits one real LLVM load/store module from a typed physical layout receipt.
// The workflow compiles and executes the emitted IR with Clang.
#include "oreslang/types/InvertedPhysicalLlvmAccessV1.hpp"

#include <cstdint>
#include <limits>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <utility>
#include <string_view>

int main(int argc, char** argv) {
    try {
        if (argc != 5 && argc != 6) throw std::invalid_argument("usage: emitter <aos|soa|aosoa|soaos> <id|enabled|weight> <row> <logical-length> [f64-hex-bits]");
#include <utility>
#include <stdexcept>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    try {
        if (argc != 5 && argc != 6) throw std::invalid_argument("usage: emitter <aos|soa|aosoa|soaos> <id|enabled|weight> <row> <logical-length> [16-hex-f64-bits]");
        oreslang::InvertedStructDecl decl;
        decl.name = "Particle";
        decl.fields = {
            {"id", oreslang::InvertedScalarKind::I64, true, 0},
            {"enabled", oreslang::InvertedScalarKind::Bool, true, 0},
            {"weight", oreslang::InvertedScalarKind::F64, true, 0}
        };
        const auto schema = oreslang::dop::hir::Layout::from_decl(decl);
        using oreslang::dop::physical_v1::LayoutKind;
        LayoutKind kind;
        const std::string layout = argv[1];
        if (layout == "aos") kind = LayoutKind::aos;
        else if (layout == "soa") kind = LayoutKind::soa;
        else if (layout == "aosoa") kind = LayoutKind::aosoa;
        else if (layout == "soaos") kind = LayoutKind::soaos;
        else throw std::invalid_argument("unknown layout");

        const std::vector<std::vector<std::uint32_t>> groups =
            layout == "soaos"
                ? std::vector<std::vector<std::uint32_t>>{{0, 2}, {1}}
                : std::vector<std::vector<std::uint32_t>>{};
        oreslang::dop::mir::InvertedPhysicalLayoutPlanV1 plan(
            schema, kind, 5, layout == "aosoa" ? 4u : 1u, groups);
        std::uint64_t bits;
        const std::string field = argv[2];
        if (field == "id") { bits = 42; }
        else if (field == "enabled") { bits = 1; }
        else if (field == "weight") { bits = 0x4045400000000000ULL; }
        else throw std::invalid_argument("unknown field");
        if (argc == 6) {
            const std::string_view raw(argv[5]);
            if (field != "weight" || raw.size() != 16 ||
                raw.find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos)
                throw std::invalid_argument("expected exactly 16 hexadecimal f64 bits");
            bits = std::stoull(std::string(raw), nullptr, 16);
            const std::string payload = argv[5];
            if (field != "weight" || payload.size() != 16 ||
                payload.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
                throw std::invalid_argument("explicit payload requires exactly 16 hexadecimal f64 digits");
            bits = std::stoull(payload, nullptr, 16);
        }
        if (argv[3][0] == '-')
            throw std::invalid_argument("row must be an unsigned decimal integer");
        std::size_t consumed = 0;
        const auto row = std::stoull(argv[3], &consumed, 10);
        if (consumed != std::string(argv[3]).size())
            throw std::invalid_argument("row must be an unsigned decimal integer");
        if (argv[4][0] == '-')
            throw std::invalid_argument("logical length must be an unsigned decimal integer");
        consumed = 0;
        const auto logical_length = std::stoull(argv[4], &consumed, 10);
        if (consumed != std::string(argv[4]).size() || logical_length == 0 || logical_length > 5)
            throw std::invalid_argument("logical length must be in 1..=5");
        oreslang::dop::hir::LinearPlan owner(schema, 5);
        for (std::size_t index = 0; index < logical_length; ++index) owner.push(3);
        auto permit = oreslang::dop::mir::InvertedPhysicalAccessPermitV1::issue(
            owner, field, row, oreslang::dop::mir::InvertedAccessKindV1::Write);
        // Exact schema includes the export bit, even for equal nominal names.
        auto different_export = decl;
        different_export.exported = !decl.exported;
        const auto other_schema = oreslang::dop::hir::Layout::from_decl(different_export);
        const oreslang::dop::mir::InvertedPhysicalLayoutPlanV1 other_plan(
            other_schema, kind, 5, layout == "aosoa" ? 4u : 1u, groups);
        if (permit.valid_for(other_plan))
            throw std::logic_error("access permit admitted mismatched export bit");
        const auto ir = oreslang::dop::mir::emit_inverted_scalar_roundtrip_ir_v1(
            plan, std::move(permit), bits);
        bool replay_denied = false;
        try {
            (void)oreslang::dop::mir::emit_inverted_scalar_roundtrip_ir_v1(
                plan, std::move(permit), bits);
        } catch (const std::logic_error&) { replay_denied = true; }
        if (!replay_denied) throw std::logic_error("access permit replay admitted");
        std::cout << ir;
        std::cout << oreslang::dop::mir::emit_inverted_scalar_roundtrip_ir_v1(
            plan, std::move(permit), bits);
        return std::cout.good() ? 0 : 74;
    } catch (const std::exception& e) {
        std::cerr << "INVERTED_LLVM_ACCESS_REJECTED: " << e.what() << "\n";
        return 2;
    }
}
