#pragma once

#include "oreslang/frontend/Parser.hpp"
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace oreslang {

// Compiler-side metadata resolution only. A returned vector is not an ABI,
// a borrow receipt, or permission to emit code. Reject constrained aliases
// until structural projection can preserve their checked value contracts.
inline std::vector<StructuralField> resolve_readonly_structural_formal(
        const Program& program, const Parameter& formal) {
    using Kind = TypeOnlyDecl::Kind;
    if (formal.structural_contract.empty() || formal.mode != Parameter::Mode::Value ||
            !formal.class_name.empty() || !formal.generic_type.empty() ||
            !formal.pending_type_alias.empty() || !formal.sum_type.empty() ||
            formal.passing != Parameter::Passing::Automatic || formal.rebindable)
        throw std::runtime_error("STRUCTURAL_FORMAL_INVALID: expected implicit readonly named shape");
    if (program.type_only_declarations.size() > 1024)
        throw std::runtime_error("STRUCTURAL_CATALOG_BUDGET: maximum 1024 declarations");
    std::unordered_map<std::string, const TypeOnlyDecl*> catalog;
    for (const auto& declaration : program.type_only_declarations) {
        if (declaration.name.empty() || !catalog.emplace(declaration.name, &declaration).second)
            throw std::runtime_error("STRUCTURAL_CATALOG_COLLISION: duplicate or empty type name");
    }
    for (const auto& cls : program.classes)
        if (catalog.count(cls.name))
            throw std::runtime_error("STRUCTURAL_CATALOG_COLLISION: class/type name collision");
    for (const auto& actor : program.actors)
        if (catalog.count(actor.name))
            throw std::runtime_error("STRUCTURAL_CATALOG_COLLISION: actor/type name collision");
    for (const auto& contract : program.contracts)
        if (catalog.count(contract.name))
            throw std::runtime_error("STRUCTURAL_CATALOG_COLLISION: contract/type name collision");
    const auto found = catalog.find(formal.structural_contract);
    if (found == catalog.end() || found->second->kind != Kind::Interface)
        throw std::runtime_error("STRUCTURAL_UNKNOWN_INTERFACE: expected named interface");
    const auto& shape = *found->second;
    if (!shape.parents.empty())
        throw std::runtime_error("STRUCTURAL_INTERFACE_INHERITANCE_UNSUPPORTED");
    if (!shape.methods.empty())
        throw std::runtime_error("STRUCTURAL_METHOD_UNSUPPORTED");
    if (shape.fields.empty() || shape.fields.size() > 16)
        throw std::runtime_error("STRUCTURAL_FIELD_BUDGET: expected 1..16 fields");

    const auto resolve_scalar = [&](std::string type) -> ScalarType {
        std::unordered_set<std::string> visited;
        for (std::size_t depth = 0; depth <= 128; ++depth) {
            if (type == "int") return ScalarType::I64;
            if (type == "bool") return ScalarType::Bool;
            if (!visited.insert(type).second)
                throw std::runtime_error("STRUCTURAL_ALIAS_CYCLE");
            const auto item = catalog.find(type);
            if (item == catalog.end() || item->second->kind != Kind::Alias)
                throw std::runtime_error("STRUCTURAL_FIELD_TYPE_UNSUPPORTED");
            if (!item->second->constraints.empty())
                throw std::runtime_error("STRUCTURAL_CONSTRAINED_ALIAS_UNSUPPORTED");
            type = item->second->alias_target;
        }
        throw std::runtime_error("STRUCTURAL_ALIAS_DEPTH_BUDGET");
    };
    std::unordered_set<std::string> names;
    std::vector<StructuralField> resolved;
    resolved.reserve(shape.fields.size());
    for (const auto& field : shape.fields) {
        if (field.name.empty() || !names.insert(field.name).second)
            throw std::runtime_error("STRUCTURAL_DUPLICATE_FIELD");
        resolved.push_back({field.name, resolve_scalar(field.type_name)});
    }
    // Recompute rather than trusting a previously populated metadata vector.
    if (!formal.structural_fields.empty()) {
        if (formal.structural_fields.size() != resolved.size())
            throw std::runtime_error("STRUCTURAL_STALE_METADATA");
        for (std::size_t i = 0; i < resolved.size(); ++i)
            if (formal.structural_fields[i].name != resolved[i].name ||
                    formal.structural_fields[i].scalar_type != resolved[i].scalar_type)
                throw std::runtime_error("STRUCTURAL_STALE_METADATA");
    }
    return resolved;
}

// The admitted ABI is synchronous, direct and local to a checked source
// unit. Validate metadata again at the typed boundary before emitting IR.
inline void validate_structural_metadata(const Program& program) {
    bool uses_projection = false;
    for (const auto& decl : program.type_only_declarations)
        if (!decl.fields.empty()) {
            Parameter shape;
            shape.structural_contract = decl.name;
            (void)resolve_readonly_structural_formal(program, shape);
            uses_projection = true;
        }
    for (const auto& fn : program.functions) {
        for (const auto& formal : fn.parameters) {
            if (formal.structural_contract.empty() && formal.structural_fields.empty()) continue;
            const auto expected = resolve_readonly_structural_formal(program, formal);
            if (formal.structural_fields.size() != expected.size())
                throw std::runtime_error("STRUCTURAL_STALE_METADATA: unresolved formal");
            if (fn.async_source_i64 || !fn.generic_parameters.empty() || fn.foreign_import ||
                    !fn.method_owner.empty() || fn.exported || !fn.c_export_u32_symbol.empty() ||
                    !fn.source_tasks.empty() || !fn.future_pipelines.empty() || fn.bounded_actor_churn ||
                    !fn.ready_await_actor.empty() || !fn.done_await_actor.empty())
                throw std::runtime_error("STRUCTURAL_FORMAL_PROFILE: synchronous local nongeneric fnc only");
            uses_projection = true;
        }
    }
    for (const auto& actor : program.actors)
        for (const auto& formal : actor.on_message.parameters)
            if (!formal.structural_contract.empty() || !formal.structural_fields.empty())
                throw std::runtime_error("STRUCTURAL_FORMAL_PROFILE: actor message projection unsupported");
    if (uses_projection && (!program.module.empty() || !program.namespace_name.empty() ||
            !program.imports.empty() || !program.namespace_imports.empty() ||
            !program.actors.empty() || !program.cooperative_loops.empty() ||
            !program.generators.empty()))
        throw std::runtime_error("STRUCTURAL_FORMAL_PROFILE: standalone synchronous source unit only");
}

} // namespace oreslang
