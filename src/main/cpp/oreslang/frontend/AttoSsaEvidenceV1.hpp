#pragma once
// Checked scalar Program to a narrow straight-line SSA sidecar.
#include "oreslang/frontend/AttoIndexDeclarationsV1.hpp"
#include "oreslang/frontend/SsaScalarBlockV1.hpp"

namespace oreslang::ssa_v1 {
inline Type scalar_type(ScalarType t) {
    if (t == ScalarType::I64) return Type::Int;
    if (t == ScalarType::Bool) return Type::Bool;
    throw std::runtime_error("unsupported SSA scalar type");
}
using Signatures = std::map<std::string, const Function*>;
using Values = std::map<std::string, Value>;
inline Value project(Block& block, const Expression& e, const Signatures& sig,
                     const Values& scope, unsigned depth = 0) {
    using K = Expression::Kind;
    using index_facts_v1::plain;
    if (depth > 128 || !plain(e)) throw std::runtime_error("unsupported SSA expression");
    if (e.kind == K::Call) {
        const auto it = sig.find(e.name);
        if (it == sig.end() || scope.count(e.name) || e.left || e.right ||
            e.arguments.size() != it->second->parameters.size() ||
            (!e.argument_names.empty() && e.argument_names.size() != e.arguments.size()) ||
            std::any_of(e.argument_names.begin(),e.argument_names.end(),[](const auto& n){return !n.empty();}))
            throw std::runtime_error("unsupported SSA call");
        const auto& f = *it->second;
        std::vector<Value> args;
        for (std::size_t i=0;i<e.arguments.size();++i) {
            if (!e.arguments[i]) throw std::runtime_error("missing SSA argument");
            auto v = project(block,*e.arguments[i],sig,scope,depth+1);
            if (v.type != scalar_type(f.parameters[i].scalar_type))
                throw std::runtime_error("SSA call operand type");
            args.push_back(v);
        }
        return block.operands(scalar_type(f.return_type),"call",args,
                              f.name + "/" + std::to_string(f.parameters.size()));
    }
    if (!e.arguments.empty() || !e.argument_names.empty())
        throw std::runtime_error("unexpected SSA arguments");
    if (!e.left && !e.right) {
        if (e.kind == K::Integer && e.name.empty()) return block.integer(e.integer);
        if (e.kind == K::Boolean && e.name.empty()) return block.boolean(e.boolean);
        if (e.kind == K::Variable) return scope.at(e.name);
        throw std::runtime_error("unsupported SSA leaf");
    }
    if (!e.left || !e.name.empty()) throw std::runtime_error("malformed SSA expression");
    auto a = project(block,*e.left,sig,scope,depth+1);
    if (!e.right) {
        if (e.kind == K::LogicalNot && a.type == Type::Bool)
            return block.operands(Type::Bool,"not",{a});
        if (e.kind == K::Negate && a.type == Type::Int) {
            auto zero=block.integer(0);
            return block.operands(Type::Int,"sub",{zero,a});
        }
        throw std::runtime_error("unsupported SSA unary operation");
    }
    auto b = project(block,*e.right,sig,scope,depth+1);
    if (a.type != b.type) throw std::runtime_error("SSA operand mismatch");
    if (e.kind == K::Equal) return block.operands(Type::Bool,"eq",{a,b});
    if (a.type != Type::Int) throw std::runtime_error("SSA integer operand required");
    switch(e.kind) {
        case K::Add: return block.operands(Type::Int,"add",{a,b});
        case K::Subtract: return block.operands(Type::Int,"sub",{a,b});
        case K::Multiply: return block.operands(Type::Int,"mul",{a,b});
        case K::Less: return block.operands(Type::Bool,"lt",{a,b});
        default: throw std::runtime_error("unsupported SSA binary operation");
    }
}
inline std::string evidence(const Program& program, std::string_view source, std::string_view unit) {
    using index_facts_v1::ascii_identifier;
    if (unit.size()>1024 || !unit.ends_with(".atto") || !index_facts_v1::logical_unit(unit) ||
        source.size()>1024*1024 || source.starts_with("\xef\xbb\xbf") || source.find('\0')!=std::string_view::npos)
        throw std::runtime_error("invalid SSA source identity");
    if (!program.imports.empty() || !program.namespace_imports.empty() || !program.module.empty() ||
        !program.namespace_name.empty() || !program.exports.empty() || !program.classes.empty() ||
        !program.actors.empty() || !program.contracts.empty() || !program.conforms.empty() ||
        !program.type_only_declarations.empty() || !program.type_constraint_descriptors.empty() ||
        !program.sum_types.empty() || !program.generators.empty() || !program.cooperative_loops.empty() ||
        program.pointer_int_plan || !program.inverted_structs.empty() || program.inverted_main ||
        program.foreign_i64_granted || program.functions.empty() || program.functions.size()>128)
        throw std::runtime_error("unsupported SSA root profile");
    Signatures sig;
    for (const auto& f:program.functions) {
        if (!ascii_identifier(f.name) || !sig.emplace(f.name,&f).second || f.parameters.size()>1024 ||
            !f.method_owner.empty() || f.native_internal || f.foreign_import || !f.c_export_u32_symbol.empty() ||
            f.exported || !f.generic_parameters.empty() || !f.return_class.empty() || !f.return_sum.empty() ||
            !f.pending_return_type_alias.empty() || f.returns_void || f.has_declared_effects ||
            f.declared_effects.bits!=0 || f.async_source_i64 || f.scalar_while || !f.source_tasks.empty() ||
            !f.future_pipelines.empty() || !f.actor_task_await_name.empty() || !f.ready_await_actor.empty() ||
            !f.done_await_actor.empty() || !f.ready_future_name.empty() || !f.ready_future_actor.empty() ||
            !f.actor_spawns.empty() || !f.actor_sends.empty() || !f.actor_actions.empty() ||
            !f.actor_stops.empty() || !f.actor_field_writes.empty() || !f.early_returns.empty() ||
            f.caught_throw_value || !f.catch_binding.empty() || !f.caught_throw_defers.empty() ||
            !f.locals.empty() || !f.statements.empty() || !f.result)
            throw std::runtime_error("unsupported SSA callable profile");
        (void)scalar_type(f.return_type);
        std::set<std::string> names;
        for (const auto& p:f.parameters) {
            if (!ascii_identifier(p.name) || !names.insert(p.name).second || p.mode!=Parameter::Mode::Value ||
                !p.class_name.empty() || !p.generic_type.empty() || !p.pending_type_alias.empty() || !p.sum_type.empty())
                throw std::runtime_error("unsupported SSA parameter");
            (void)scalar_type(p.scalar_type);
        }
    }
    Budget budget;
    std::vector<std::string> functions;
    for (const auto& f:program.functions) {
        Block block(budget);
        Values scope;
        for (const auto& p:f.parameters) scope.emplace(p.name,block.param(scalar_type(p.scalar_type)));
        const auto result=project(block,*f.result,sig,scope);
        functions.push_back(block.finish(f.name+"/"+std::to_string(f.parameters.size()),scalar_type(f.return_type),result));
    }
    const std::vector<std::uint8_t> bytes(source.begin(),source.end());
    const auto out="{\"schema\":\"atto-ssa-evidence-v1\",\"unit\":"+index_facts_v1::json_unit(unit)+
        ",\"source_sha256\":"+quote(package_interface::sha256(bytes))+
        ",\"compiler\":\"atto-source.llvm\",\"compiler_version\":\"llvm-scalar-ssa-v1\",\"functions\":["+
        join(functions)+"]}\n";
    if (out.size()>1048576) throw std::runtime_error("SSA output budget");
    return out;
}
} // namespace oreslang::ssa_v1
