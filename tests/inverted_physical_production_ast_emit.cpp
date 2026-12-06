// Parse an actual Atto inverted value-schema declaration before deriving
// the typed physical layout and emitting the native LLVM load/store probe.
// This exercises production Parser.cpp -> InvertedStructDecl -> typed layout;
// it is still a restricted schema/physical-access probe, not general guest
// lowering or ownership/allocator certification.
#include "oreslang/frontend/Parser.hpp"
#include "oreslang/types/InvertedPhysicalAccessPermitV1.hpp"
#include "oreslang/types/InvertedTypedPlan.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using oreslang::dop::mir::InvertedPhysicalLayoutPlanV1;
using oreslang::dop::physical_v1::LayoutKind;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
}

int main(int argc, char** argv) {
    try {
        if (argc != 4)
            throw std::invalid_argument(
                "usage: emitter <aos|soa|aosoa|soaos> <id|enabled|weight> <row>");

        constexpr std::string_view source = R"atto(
define inverted struct Particle as
    let id: i64;
    let enabled: bool;
    let weight: f64;
end
)atto";
        const auto program = oreslang::parse_unresolved_program(source);
        require(program.inverted_structs.size() == 1,
                "production parser did not preserve the inverted value schema");
        require(program.functions.empty() && program.classes.empty() &&
                    program.actors.empty() && !program.inverted_main,
                "schema-only parser fixture unexpectedly admitted executable code");

        const auto schema =
            oreslang::dop::hir::Layout::from_decl(program.inverted_structs.front());
        require(schema.name() == "Particle" && schema.columns() == 3,
                "production schema identity/arity mismatch");
        require(schema.column(0).name == "id" &&
                    schema.column(0).type == oreslang::InvertedScalarKind::I64 &&
                    schema.column(0).mutable_field,
                "production i64 field metadata mismatch");
        require(schema.column(1).name == "enabled" &&
                    schema.column(1).type == oreslang::InvertedScalarKind::Bool &&
                    schema.column(1).mutable_field,
                "production bool field metadata mismatch");
        require(schema.column(2).name == "weight" &&
                    schema.column(2).type == oreslang::InvertedScalarKind::F64 &&
                    schema.column(2).mutable_field,
                "production f64 field metadata mismatch");

        const std::string layout = argv[1];
        LayoutKind kind;
        if (layout == "aos") kind = LayoutKind::aos;
        else if (layout == "soa") kind = LayoutKind::soa;
        else if (layout == "aosoa") kind = LayoutKind::aosoa;
        else if (layout == "soaos") kind = LayoutKind::soaos;
        else throw std::invalid_argument("unknown layout");

        const std::vector<std::vector<std::uint32_t>> groups =
            layout == "soaos"
                ? std::vector<std::vector<std::uint32_t>>{{0, 2}, {1}}
                : std::vector<std::vector<std::uint32_t>>{};
        InvertedPhysicalLayoutPlanV1 plan(
            schema, kind, 5, layout == "aosoa" ? 4u : 1u, groups);

        std::uint32_t column;
        std::uint64_t bits;
        const std::string field = argv[2];
        if (field == "id") {
            column = 0;
            bits = 42;
        } else if (field == "enabled") {
            column = 1;
            bits = 1;
        } else if (field == "weight") {
            column = 2;
            bits = 0x4045400000000000ULL; // IEEE-754 binary64 42.5
        } else {
            throw std::invalid_argument("unknown field");
        }

        if (argv[3][0] == '-')
            throw std::invalid_argument("row must be an unsigned decimal integer");
        std::size_t consumed = 0;
        const auto row = std::stoull(argv[3], &consumed, 10);
        if (consumed != std::string(argv[3]).size())
            throw std::invalid_argument("row must be an unsigned decimal integer");
        oreslang::dop::hir::LinearPlan owner(schema, 5);
        for (std::size_t index = 0; index < 5; ++index) owner.push(3);
        auto permit = InvertedPhysicalAccessPermitV1::issue(
            owner, field, row, InvertedAccessKindV1::Write);
        std::cout << oreslang::dop::mir::emit_inverted_scalar_roundtrip_ir_v1(
            plan, permit, bits);
        return std::cout.good() ? 0 : 74;
    } catch (const std::exception& error) {
        std::cerr << "INVERTED_LLVM_ACCESS_REJECTED: " << error.what() << "\n";
        return 2;
    }
}
