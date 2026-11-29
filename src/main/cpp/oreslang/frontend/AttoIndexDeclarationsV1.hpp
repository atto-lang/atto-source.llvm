#pragma once

// Host-only, partial projection of the compiler's checked Program.
// Never linked into generated guest IR. No source-text reconstruction.
#include "oreslang/frontend/Parser.hpp"
#include "oreslang/frontend/NativeOresiV1Admission.hpp"
#include <algorithm>
#include <cstdint>
#include <set>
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
        ",\"compiler\":\"atto-source.llvm\",\"compiler_version\":\"llvm-declarations-v1\""
        ",\"compiler_git_sha\":null,\"outcome\":\"accepted\",\"diagnostic\":null"
        ",\"precision\":\"none\",\"lines\":" + std::to_string(lines) + "}\n";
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
        out += "{\"kind\":\"function\",\"id\":" + json_ascii(id) +
            ",\"qname\":" + json_ascii(f.name) + ",\"arity\":" + std::to_string(f.parameters.size()) +
            ",\"owner\":\"top\",\"ret\":" + json_ascii(ret) +
            ",\"suspends\":false,\"line\":0,\"col\":0,\"end_line\":0"
            ",\"coverage\":\"partial\",\"gaps\":[\"body-not-exported\",\"spans-not-exported\"],\"rejected\":null}\n";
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
    }
    return out;
}
} // namespace oreslang::index_facts_v1
