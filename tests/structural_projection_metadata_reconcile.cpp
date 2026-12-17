// Preparatory schema-only integration of #498 against current main.
// This gate does not admit structural source expressions or qualify lowering.
#include "oreslang/frontend/Parser.hpp"
#include <cstdlib>
#include <type_traits>
#include <utility>

static void check(bool ok) { if (!ok) std::abort(); }
int main() {
    using namespace oreslang;
    static_assert(std::is_aggregate_v<Parameter>);
    static_assert(std::is_aggregate_v<TypeOnlyDecl>);
    // Original positional aggregate initializers must remain source compatible.
    Parameter old{"x", "", "", "", ScalarType::Bool, Parameter::Mode::Borrow, ""};
    check(old.name == "x" && old.scalar_type == ScalarType::Bool &&
          old.mode == Parameter::Mode::Borrow && old.structural_contract.empty() &&
          old.structural_fields.empty());
    TypeOnlyDecl decl{TypeOnlyDecl::Kind::Alias, "T", "", false, "int", {}, {}, {}};
    check(decl.kind == TypeOnlyDecl::Kind::Alias && decl.alias_target == "int" &&
          decl.fields.empty());
    Parameter projected{};
    projected.name = "record";
    projected.structural_contract = "NamedReadonly";
    projected.structural_fields.push_back({"value", ScalarType::I64});
    projected.structural_fields.push_back({"ok", ScalarType::Bool});
    auto copy = projected;
    check(copy.structural_contract == "NamedReadonly" && copy.structural_fields.size() == 2 &&
          copy.structural_fields[0].name == "value" &&
          copy.structural_fields[1].scalar_type == ScalarType::Bool);
    TypeOnlyDecl shape{};
    shape.kind = TypeOnlyDecl::Kind::Interface;
    shape.fields.push_back({"value", "int"});
    shape.fields.push_back({"ok", "bool"});
    check(shape.fields.size() == 2 && shape.fields[0].type_name == "int" &&
          shape.fields[1].name == "ok");
}
