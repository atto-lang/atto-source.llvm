// Parse an actual Atto inverted value-schema declaration before deriving
// the typed physical layout and emitting the native LLVM load/store probe.
// This exercises production Parser.cpp -> InvertedStructDecl -> typed layout;
// it is still a restricted schema/physical-access probe, not general guest
// lowering or ownership/allocator certification.
#include "oreslang/frontend/Parser.hpp"
#include "oreslang/types/InvertedPhysicalLlvmAccessV1.hpp"
#include "oreslang/types/InvertedTypedPlan.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using oreslang::dop::mir::InvertedPhysicalLayoutPlanV1;
using oreslang::dop::mir::InvertedPhysicalAccessPermitV1;
using oreslang::dop::mir::InvertedAccessKindV1;
using oreslang::dop::physical_v1::LayoutKind;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
template<class F> void must_reject(F&& action, const char* message) {
    try { action(); }
    catch (const std::logic_error&) { return; }
    throw std::runtime_error(message);
}
void verify_owner_permit_gates(const oreslang::dop::hir::Layout& schema,
                               const InvertedPhysicalLayoutPlanV1& physical) {
    using oreslang::dop::mir::InvertedAccessKindV1;
    using oreslang::dop::mir::InvertedPhysicalAccessPermitV1;
    using oreslang::dop::hir::LinearPlan;

    LinearPlan stale(schema, physical.rows());
    stale.push(schema.columns());
    auto permit = InvertedPhysicalAccessPermitV1::issue(
        stale, "id", 0, InvertedAccessKindV1::Write);
    require(permit.valid_for(physical), "fresh owner permit was not valid");
    stale.snapshot(0);
    require(!permit.valid_for(physical),
            "permit remained valid after owner operation stream advanced");

    // A permit must fail closed after its issuing LinearPlan is destroyed.
    // It must not retain or dereference a dangling LinearPlan pointer.
    std::optional<InvertedPhysicalAccessPermitV1> orphaned_permit;
    {
        auto short_lived = std::make_unique<LinearPlan>(schema, physical.rows());
        short_lived->push(schema.columns());
        orphaned_permit.emplace(InvertedPhysicalAccessPermitV1::issue(
            *short_lived, "id", 0, InvertedAccessKindV1::Write));
        require(orphaned_permit->valid_for(physical),
                "live short-lived owner permit was not valid");
    }
    require(!orphaned_permit->valid_for(physical),
            "permit remained valid after issuing LinearPlan destruction");
    must_reject([&] {
        (void)orphaned_permit->consume_for(physical);
    }, "destroyed LinearPlan permit was consumed");

    LinearPlan mutably_borrowed(schema, physical.rows());
    mutably_borrowed.push(schema.columns());
    mutably_borrowed.borrow_write("id");
    must_reject([&] {
        (void)InvertedPhysicalAccessPermitV1::issue(
            mutably_borrowed, "id", 0, InvertedAccessKindV1::Read);
    }, "read access was admitted while mutable loan was active");

    LinearPlan shared_borrowed(schema, physical.rows());
    shared_borrowed.push(schema.columns());
    shared_borrowed.borrow_read("weight");
    must_reject([&] {
        (void)InvertedPhysicalAccessPermitV1::issue(
            shared_borrowed, "weight", 0, InvertedAccessKindV1::Write);
    }, "write access was admitted while shared loan was active");

    LinearPlan closed(schema, physical.rows());
    closed.push(schema.columns());
    closed.close();
    must_reject([&] {
        (void)InvertedPhysicalAccessPermitV1::issue(
            closed, "id", 0, InvertedAccessKindV1::Read);
    }, "closed owner minted an access permit");

    oreslang::InvertedStructDecl other_decl;
    other_decl.name = "OtherParticle";
    other_decl.fields = {
        {"id", oreslang::InvertedScalarKind::I64, true, 0},
        {"enabled", oreslang::InvertedScalarKind::Bool, true, 0},
        {"weight", oreslang::InvertedScalarKind::F64, true, 0}
    };
    const auto other_schema = oreslang::dop::hir::Layout::from_decl(other_decl);
    const InvertedPhysicalLayoutPlanV1 other_physical(
        other_schema, oreslang::dop::physical_v1::LayoutKind::aos, 1);
    LinearPlan fresh_owner(schema, 1);
    fresh_owner.push(schema.columns());
    auto fresh_permit = InvertedPhysicalAccessPermitV1::issue(
        fresh_owner, "id", 0, InvertedAccessKindV1::Write);
    require(!fresh_permit.valid_for(other_physical),
            "live owner permit was accepted for a different nominal schema");

    oreslang::InvertedStructDecl same_name_different_shape;
    same_name_different_shape.name = "Particle";
    same_name_different_shape.fields = {
        {"id", oreslang::InvertedScalarKind::I64, true, 0},
        {"enabled", oreslang::InvertedScalarKind::Bool, true, 0},
        {"weight", oreslang::InvertedScalarKind::I64, true, 0}
    };
    const auto changed_schema =
        oreslang::dop::hir::Layout::from_decl(same_name_different_shape);
    const InvertedPhysicalLayoutPlanV1 changed_physical(
        changed_schema, oreslang::dop::physical_v1::LayoutKind::aos, 1);
    require(!fresh_permit.valid_for(changed_physical),
            "permit accepted same-named schema with different non-target field type");

    LinearPlan wider_owner(schema, physical.rows());
    wider_owner.push(schema.columns());
    auto wider_permit = InvertedPhysicalAccessPermitV1::issue(
        wider_owner, "id", 0, InvertedAccessKindV1::Write);
    const InvertedPhysicalLayoutPlanV1 undersized_physical(
        schema, oreslang::dop::physical_v1::LayoutKind::aos, 1);
    require(!wider_permit.valid_for(undersized_physical),
            "owner permit accepted a physical plan with different capacity");
}
}

int main(int argc, char** argv) {
    try {
        if (argc != 5 && argc != 6)
            throw std::invalid_argument(
                "usage: emitter <aos|soa|aosoa|soaos> <id|enabled|weight> <row> <logical-length> [f64-bits-hex]");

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
        verify_owner_permit_gates(schema, plan);

        std::uint64_t bits;
        const std::string field = argv[2];
        if (field == "id") {
            bits = 42;
        } else if (field == "enabled") {
            bits = 1;
        } else if (field == "weight") {
            bits = 0x4045400000000000ULL; // IEEE-754 binary64 42.5
        } else {
            throw std::invalid_argument("unknown field");
        }
        if (argc == 6) {
            if (field != "weight" || argv[5][0] == '-')
                throw std::invalid_argument("hex payload override is supported only for f64 weight");
            consumed = 0;
            bits = std::stoull(argv[5], &consumed, 16);
            if (consumed != std::string(argv[5]).size())
                throw std::invalid_argument("f64 payload must be a complete unsigned hexadecimal word");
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
        if (consumed != std::string(argv[4]).size() ||
            logical_length == 0 || logical_length > 5)
            throw std::invalid_argument("logical length must be in 1..=5");
        oreslang::dop::hir::LinearPlan owner(schema, 5);
        for (std::size_t index = 0; index < logical_length; ++index) owner.push(3);
        auto permit = InvertedPhysicalAccessPermitV1::issue(
            owner, field, row, InvertedAccessKindV1::Write);
        const auto emitted_ir = oreslang::dop::mir::emit_inverted_scalar_roundtrip_ir_v1(
            plan, std::move(permit), bits);
        must_reject([&] {
            (void)oreslang::dop::mir::emit_inverted_scalar_roundtrip_ir_v1(
                plan, std::move(permit), bits);
        }, "access permit was replayed after its first emission");
        std::cout << emitted_ir;
        return std::cout.good() ? 0 : 74;
    } catch (const std::exception& error) {
        std::cerr << "INVERTED_LLVM_ACCESS_REJECTED: " << error.what() << "\n";
        return 2;
    }
}
