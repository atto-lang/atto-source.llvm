#pragma once

// Host-only, partial projection of the compiler's checked Program.
// Never linked into generated guest IR. No source-text reconstruction.
#include "oreslang/frontend/Parser.hpp"
#include "oreslang/frontend/NativeOresiV1Admission.hpp"
#include <algorithm>
#include <cstdint>
#include <set>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace oreslang::index_facts_v1 {
inline bool ascii_identifier(std::string_view s) {
    const auto alpha = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };
    return !s.empty() && s.size() <= 128 && alpha(s.front()) &&
        std::all_of(s.begin(), s.end(), [&](char c) {
            return alpha(c) || (c >= '0' && c <= '9');
        });
}
inline bool logical_unit(std::string_view s) {
    if (s.size() < 6 || s.size() > 512 || s.substr(s.size() - 5) != ".atto")
        return false;
    while (!s.empty()) {
        const auto sep = s.find('/');
        const auto part = s.substr(0, sep);
        if (part.empty() || part == "." || part == ".." ||
            !std::all_of(part.begin(), part.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            })) return false;
        if (sep == std::string_view::npos) return true;
        s.remove_prefix(sep + 1);
    }
    return false;
}
inline std::string scalar_name(ScalarType t) {
    switch (t) {
        case ScalarType::I64: return "int";
        case ScalarType::Bool: return "bool";
        default: throw std::runtime_error("index pilot requires int/bool declarations");
    }
}
inline std::string json_ascii(std::string_view s) {
    // All callers supply validated ASCII identifiers, logical paths or digests.
    // Keep this invariant explicit rather than writing malformed JSON.
    for (unsigned char c : s)
        if (c < 32 || c >= 127 || c == '"' || c == '\\')
            throw std::runtime_error("index pilot invalid JSON string");
    return "\"" + std::string(s) + "\"";
}

// A bounded, all-or-nothing projection of a straight-line scalar body.
using Scope = std::map<std::string, std::string>;
using Reads = std::set<std::string>;
inline bool plain(const Expression& e) {
    return !e.native_box_read && e.resolved_class.empty() && e.sum_type.empty() &&
        !e.trap_origin && !e.pipeline_stage && e.console_receiver.empty() &&
        e.type_arguments.empty() && !e.type_arguments_present &&
        !e.condition && !e.condition_lhs && !e.condition_rhs &&
        !e.when_true && !e.when_false && e.recur_names.empty() &&
        e.recur_initializers.empty() && e.recur_predicates.empty() &&
        e.recur_results.empty() && e.recur_updates.empty();
}
inline std::string tail() { return ",\"line\":0,\"col\":0,\"guard\":null}\n"; }
inline void flow(std::string& out, const std::string& fn, const std::string& dst,
                 const std::string& src, const char* rel) {
    out += "{\"kind\":\"flow\",\"fn\":" + json_ascii(fn) +
        ",\"dst\":" + json_ascii(dst) + ",\"src\":" + json_ascii(src) +
        ",\"rel\":" + json_ascii(rel) + tail();
}
inline bool scalar_reads(const Expression& e, const Scope& scope,
                         const std::string& fn, Reads& reads, std::string& out,
                         unsigned depth = 0) {
    using K = Expression::Kind;
    if (depth > 32 || out.size() > 4u*1024u*1024u || !plain(e) ||
        !e.arguments.empty() || !e.argument_names.empty()) return false;
    switch (e.kind) {
        case K::Integer: case K::Boolean:
            return !e.left && !e.right && e.name.empty();
        case K::Variable: {
            const auto it = scope.find(e.name);
            if (it == scope.end() || e.left || e.right) return false;
            reads.insert(it->second);
            out += "{\"kind\":\"ref\",\"fn\":" + json_ascii(fn) +
                ",\"binding\":" + json_ascii(it->second) +
                ",\"access\":\"read\"" + tail();
            return true;
        }
        case K::Negate: case K::LogicalNot:
            return e.name.empty() && e.left && !e.right &&
                scalar_reads(*e.left, scope, fn, reads, out, depth+1);
        case K::Add: case K::Subtract: case K::Multiply:
        case K::Equal: case K::NotEqual: case K::Less: case K::LessEqual:
        case K::Greater: case K::GreaterEqual:
            return e.name.empty() && e.left && e.right &&
                scalar_reads(*e.left, scope, fn, reads, out, depth+1) &&
                scalar_reads(*e.right, scope, fn, reads, out, depth+1);
        default: return false;
    }
}
inline bool value_facts(const Expression& e, const Scope& scope,
                        const std::set<std::string>& ids, const std::string& fn,
                        const std::string& dst, std::string& out) {
    using K = Expression::Kind;
    if (e.kind != K::Call) {
        Reads reads;
        if (!scalar_reads(e, scope, fn, reads, out)) return false;
        for (const auto& src : reads)
            flow(out, fn, dst, src, e.kind == K::Variable ? "COPIED_FROM" : "DERIVED_FROM");
        return true;
    }
    if (!plain(e) || e.left || e.right || !ascii_identifier(e.name) ||
        (!e.argument_names.empty() && e.argument_names.size() != e.arguments.size()) ||
        std::any_of(e.argument_names.begin(), e.argument_names.end(),
                    [](const auto& n) { return !n.empty(); })) return false;
    const auto callee = e.name + "/" + std::to_string(e.arguments.size());
    if (!ids.count(callee)) return false;
    std::string args = "[";
    for (std::size_t i=0; i<e.arguments.size(); ++i) {
        Reads reads;
        const auto& arg = e.arguments[i];
        if (!arg || !scalar_reads(*arg, scope, fn, reads, out)) return false;
        if (i) args += ",";
        const bool direct = arg->kind == K::Variable;
        args += "{\"reads\":[";
        bool first = true;
        for (const auto& src : reads) {
            if (!first) args += ",";
            first = false;
            args += json_ascii(src);
            flow(out, fn, callee + "#param" + std::to_string(i), src,
                 direct ? "PASSED_AS" : "PASSED_DERIVED");
        }
        args += std::string("],\"direct\":") + (direct ? "true}" : "false}");
    }
    out += "{\"kind\":\"call\",\"fn\":" + json_ascii(fn) +
        ",\"callee\":" + json_ascii(callee) +
        ",\"call_kind\":\"call\",\"certainty\":\"EXACT\",\"args\":" + args + "]" + tail();
    flow(out, fn, dst, callee + "#return", "RETURNED_FROM");
    return true;
}
inline bool body_facts(const Function& f, const std::set<std::string>& ids,
                       const std::string& fn, std::string& output) {
    if (f.returns_void || !f.result || !f.statements.empty() ||
        !f.early_returns.empty() || f.caught_throw_value || !f.catch_binding.empty() ||
        !f.caught_throw_defers.empty() || !f.actor_field_writes.empty() ||
        f.locals.size() > 1024) return false;
    Scope scope;
    for (const auto& p : f.parameters) {
        if (!ascii_identifier(p.name) || !scope.emplace(p.name, fn+"#"+p.name+"@0").second)
            return false;
    }
    std::string records;
    for (const auto& l : f.locals) {
        if (!ascii_identifier(l.name) || scope.count(l.name) || !l.initializer ||
            l.heap_owned || l.native_box_i64 || l.int_array || !l.array_record_class.empty() ||
            l.record_view || !l.class_name.empty() || l.new_class ||
            !l.constructor_arguments.empty() || l.move_class || !l.move_source.empty() ||
            l.owner_mutable || l.field_mutable || !l.pending_type_alias.empty() ||
            !l.sum_type.empty() || !l.task_await_name.empty() ||
            !l.future_await_name.empty() || l.explicit_factory_take ||
            (l.scalar_type != ScalarType::I64 && l.scalar_type != ScalarType::Bool))
            return false;
        const auto key = fn + "#" + l.name + "@0";
        records += "{\"kind\":\"binding\",\"id\":" + json_ascii(key) +
            ",\"fn\":" + json_ascii(fn) + ",\"name\":" + json_ascii(l.name) +
            ",\"type\":" + json_ascii(scalar_name(l.scalar_type)) +
            ",\"mutable\":" + (l.assignable ? "true" : "false") +
            ",\"role\":\"local\",\"param_index\":null,\"line\":0,\"col\":0}\n";
        if (!value_facts(*l.initializer, scope, ids, fn, key, records)) return false;
        scope.emplace(l.name, key);
        if (records.size() > 4u*1024u*1024u) return false;
    }
    if (!value_facts(*f.result, scope, ids, fn, fn+"#return", records) ||
        records.size() > 4u*1024u*1024u) return false;
    output += records;
    return true;
}

// Only a checked single-return positional call with literal/parameter operands.
// No call edge is inferred from source spelling or an unsupported body.
inline std::string direct_return_call(const Program& program, const Function& caller) {
    using K = Expression::Kind;
    if (!caller.result || caller.result->kind != K::Call || caller.returns_void ||
        !caller.locals.empty() || !caller.statements.empty() ||
        !caller.early_returns.empty() || caller.caught_throw_value ||
        !caller.caught_throw_defers.empty() || !caller.catch_binding.empty())
        return {};
    const auto& e = *caller.result;
    if (!ascii_identifier(e.name) || e.trap_origin || e.pipeline_stage ||
        e.type_arguments_present || !e.type_arguments.empty() || e.native_box_read ||
        e.left || e.right || e.condition || e.condition_lhs || e.condition_rhs ||
        e.when_true || e.when_false || !e.resolved_class.empty() || !e.sum_type.empty() ||
        (!e.argument_names.empty() &&
         (e.argument_names.size() != e.arguments.size() ||
          std::any_of(e.argument_names.begin(), e.argument_names.end(),
                      [](const std::string& n) { return !n.empty(); }))))
        return {};
    const Function* target = nullptr;
    for (const auto& f : program.functions) {
        if (f.name != e.name || f.parameters.size() != e.arguments.size()) continue;
        if (target) return {};
        target = &f;
    }
    if (!target || target->returns_void || target->return_type != caller.return_type)
        return {};
    const auto id = caller.name + "/" + std::to_string(caller.parameters.size());
    std::string args;
    for (std::size_t i = 0; i < e.arguments.size(); ++i) {
        if (!e.arguments[i]) return {};
        const auto& a = *e.arguments[i];
        if (a.left || a.right || a.condition || a.condition_lhs || a.condition_rhs ||
            a.when_true || a.when_false || !a.arguments.empty() ||
            !a.resolved_class.empty() || !a.sum_type.empty() ||
            a.native_box_read || a.trap_origin || a.pipeline_stage ||
            a.type_arguments_present || !a.type_arguments.empty())
            return {};
        std::string reads;
        bool direct = false;
        ScalarType type = ScalarType::I64;
        if (a.kind == K::Variable) {
            const auto p = std::find_if(caller.parameters.begin(), caller.parameters.end(),
                [&](const Parameter& p) { return p.name == a.name; });
            if (p == caller.parameters.end()) return {};
            type = p->scalar_type;
            reads = json_ascii(id + "#" + p->name + "@0");
            direct = true;
        } else if (a.kind == K::Boolean) {
            type = ScalarType::Bool;
        } else if (a.kind != K::Integer) {
            return {};
        }
        if (target->parameters[i].scalar_type != type) return {};
        if (i != 0) args += ",";
        args += "{\"reads\":[" + reads + "],\"direct\":" + (direct ? "true" : "false") + "}";
    }
    const auto callee = target->name + "/" + std::to_string(target->parameters.size());
    return "{\"kind\":\"call\",\"fn\":" + json_ascii(id) +
        ",\"callee\":" + json_ascii(callee) +
        ",\"call_kind\":\"call\",\"certainty\":\"EXACT\",\"line\":0,\"col\":0"
        ",\"guard\":null,\"args\":[" + args + "]}\n";
}

inline std::string declarations(const Program& program, std::string_view source,
                                std::string_view unit) {
    if (!logical_unit(unit)) throw std::runtime_error("index pilot invalid logical unit");
    if (!program.imports.empty() || !program.namespace_imports.empty() ||
        !program.module.empty() || !program.namespace_name.empty() ||
        !program.exports.empty() || !program.classes.empty() || !program.actors.empty() ||
        !program.contracts.empty() || !program.conforms.empty() ||
        !program.type_only_declarations.empty() || !program.type_constraint_descriptors.empty() ||
        !program.sum_types.empty() || !program.generators.empty() ||
        !program.cooperative_loops.empty() || program.pointer_int_plan ||
        !program.inverted_structs.empty() || program.inverted_main ||
        program.foreign_i64_granted || program.functions.empty())
        throw std::runtime_error("index pilot requires closed root scalar declarations");

    const std::vector<std::uint8_t> bytes(source.begin(), source.end());
    const auto digest = package_interface::sha256(bytes);
    const auto lines = std::count(source.begin(), source.end(), '\n') +
        (!source.empty() && source.back() != '\n' ? 1 : 0);
    std::string out = "{\"kind\":\"unit\",\"schema\":\"atto-index-facts-v1\",\"unit\":" +
        json_ascii(unit) + ",\"source_sha256\":" + json_ascii(digest) +
        ",\"compiler\":\"atto-source.llvm\",\"compiler_version\":\"llvm-straightline-v1\""
        ",\"compiler_git_sha\":null,\"outcome\":\"accepted\",\"diagnostic\":null"
        ",\"precision\":\"none\",\"lines\":" + std::to_string(lines) + "}\n";
    std::set<std::string> callable_ids;
    for (const auto& f : program.functions)
        if (!callable_ids.insert(f.name + "/" + std::to_string(f.parameters.size())).second)
            throw std::runtime_error("index pilot ambiguous overload identity");
    std::set<std::string> identities;
    for (const auto& f : program.functions) {
        if (!ascii_identifier(f.name) || !f.method_owner.empty() || f.native_internal ||
            f.foreign_import || !f.c_export_u32_symbol.empty() || f.exported ||
            !f.generic_parameters.empty() || !f.return_class.empty() ||
            !f.return_sum.empty() || !f.pending_return_type_alias.empty() ||
            f.async_source_i64 || f.scalar_while || !f.source_tasks.empty() ||
            !f.future_pipelines.empty() || !f.actor_task_await_name.empty() ||
            !f.ready_await_actor.empty() || !f.done_await_actor.empty() ||
            !f.ready_future_name.empty() || !f.actor_spawns.empty() ||
            !f.actor_sends.empty() || !f.actor_actions.empty() || !f.actor_stops.empty())
            throw std::runtime_error("index pilot unsupported callable declaration");
        const auto id = f.name + "/" + std::to_string(f.parameters.size());
        if (!identities.insert(id).second)
            throw std::runtime_error("index pilot ambiguous overload identity");
        const auto ret = f.returns_void ? std::string("void") : scalar_name(f.return_type);
        std::string body;
        const bool projected = body_facts(f, callable_ids, id, body);
        out += "{\"kind\":\"function\",\"id\":" + json_ascii(id) +
            ",\"qname\":" + json_ascii(f.name) + ",\"arity\":" + std::to_string(f.parameters.size()) +
            ",\"owner\":\"top\",\"ret\":" + json_ascii(ret) +
            ",\"suspends\":false,\"line\":0,\"col\":0,\"end_line\":0"
            ",\"coverage\":\"partial\",\"gaps\":[" +
            std::string(projected ? "\"control-and-sites-not-exported\"" : "\"body-not-exported\"") +
            ",\"spans-not-exported\"],\"rejected\":null}\n";
        std::set<std::string> names;
        for (std::size_t i = 0; i < f.parameters.size(); ++i) {
            const auto& p = f.parameters[i];
            if (!ascii_identifier(p.name) || !names.insert(p.name).second ||
                p.mode != Parameter::Mode::Value || !p.class_name.empty() ||
                !p.generic_type.empty() || !p.pending_type_alias.empty() || !p.sum_type.empty())
                throw std::runtime_error("index pilot unsupported parameter declaration");
            out += "{\"kind\":\"binding\",\"id\":" + json_ascii(id + "#" + p.name + "@0") +
                ",\"fn\":" + json_ascii(id) + ",\"name\":" + json_ascii(p.name) +
                ",\"type\":" + json_ascii(scalar_name(p.scalar_type)) +
                ",\"mutable\":false,\"role\":\"param\",\"param_index\":" + std::to_string(i) +
                ",\"line\":0,\"col\":0}\n";
        }
        if (projected) out += body;
        if (out.size() > 16u*1024u*1024u)
            throw std::runtime_error("index pilot fact stream exceeds budget");
    }
    for (const auto& f : program.functions) out += direct_return_call(program, f);
    return out;
}
} // namespace oreslang::index_facts_v1
