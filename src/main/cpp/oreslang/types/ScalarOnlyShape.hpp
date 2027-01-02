#pragma once
#include "oreslang/frontend/Parser.hpp"
#include <stdexcept>
#include <string>

namespace oreslang {
// Shared refusal for the narrow scalar-only exporters. They read a few fields
// of the AST, so every construct they do not model must be rejected by name.
// Add a check here whenever Program, Function or Parameter gains a field.
inline void require_scalar_only_shape(const Program& p, const char* lane) {
    const auto refuse = [&](const char* what) {
        throw std::runtime_error(std::string(lane) + " does not support " + what);
    };
    if (p.native_continuation || p.pointer_int_plan || p.foreign_i64_granted)
        refuse("continuations, pointers or foreign grants");
    if (!p.imports.empty() || !p.namespace_imports.empty()) refuse("imports");
    if (!p.cooperative_loops.empty() || !p.generators.empty()) refuse("loops or generators");
    if (!p.classes.empty() || !p.actors.empty() || !p.protocols.empty() ||
            !p.protocol_actors.empty() || p.protocol_guest)
        refuse("classes, actors or protocols");
    if (!p.contracts.empty() || !p.type_only_declarations.empty() ||
            !p.type_constraint_descriptors.empty() || !p.conforms.empty() ||
            !p.sum_types.empty() || !p.inverted_structs.empty() || p.inverted_main)
        refuse("type or contract declarations");
    for (const auto& f : p.functions) {
        if (f.returns_void || f.return_type != ScalarType::I64 ||
                !f.pending_return_type_alias.empty() || !f.return_class.empty() ||
                !f.return_sum.empty())
            refuse("non-int results");
        if (f.scalar_while || f.bounded_actor_churn) refuse("loops");
        if (!f.source_tasks.empty() || !f.future_pipelines.empty() || f.async_source_i64 ||
                !f.actor_task_await_name.empty() || !f.ready_await_actor.empty() ||
                !f.done_await_actor.empty() || !f.ready_future_name.empty())
            refuse("tasks, futures or suspension");
        if (!f.method_owner.empty() || f.native_internal || f.foreign_import ||
                !f.c_export_u32_symbol.empty())
            refuse("methods, linked or foreign functions");
        for (const auto& a : f.parameters)
            if (a.scalar_type != ScalarType::I64 || !a.sum_type.empty() ||
                    !a.pending_type_alias.empty() || !a.structural_contract.empty() ||
                    !a.structural_fields.empty() || a.passing != Parameter::Passing::Automatic)
                refuse("non-int parameters");
    }
}
} // namespace oreslang
