#include "oreslang/frontend/MethodResolver.hpp"
#include "oreslang/frontend/CallableSelector.hpp"
#include <functional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace oreslang {
void resolve_native_methods(Program& program) {
    std::unordered_map<std::string, const ClassDecl*> classes;
    for (const auto& cls : program.classes) {
        if (!classes.emplace(cls.name, &cls).second)
            throw std::runtime_error("duplicate compiler-owned nominal class identity");
        // Linked/generated IR is not trusted to preserve parser uniqueness:
        // validate every method slot, including slots that have no callers.
        std::unordered_set<std::string> seen_slots;
        for (const auto& method : cls.methods)
            if (!seen_slots.insert(native_function_slot(method.static_member ? native_static_member_name(cls.name, method.name) : method.name, method.arity)).second)
                throw std::runtime_error("duplicate compiler-owned native method slot");
    }
    std::unordered_map<std::string, const Function*> functions;
    for (const auto& fn : program.functions)
        functions.emplace(native_function_slot(fn.name, fn.parameters.size()), &fn);
    auto infer_class_result = [&](LocalBinding& binding) {
        if (!binding.inferred_scalar || !binding.initializer ||
                binding.initializer->kind != Expression::Kind::Call) return;
        const auto& call = *binding.initializer;
        const auto target = functions.find(native_function_slot(call.name, call.arguments.size()));
        if (target == functions.end() || target->second->return_class.empty()) return;
        binding.class_name = target->second->return_class;
        binding.inferred_scalar = false;
        binding.record_view = true;
    };
    for (auto& fn : program.functions) {
        if (fn.static_member && fn.method_owner.empty())
            throw std::runtime_error("static member has no nominal owner");
        if (!fn.method_owner.empty()) {
            if (!classes.count(fn.method_owner) || (!fn.static_member && (fn.parameters.empty()
                    || fn.parameters.front().name != "self"
                    || fn.parameters.front().class_name != fn.method_owner)))
                throw std::runtime_error("invalid compiler-owned method receiver");
            if (fn.static_member) {
                const auto& cls = *classes.at(fn.method_owner);
                const ClassMethod* signature = nullptr;
                for (const auto& member : cls.methods) {
                    if (!member.static_member || fn.name != native_static_member_name(cls.name, member.name) ||
                            fn.parameters.size() != member.arity) continue;
                    if (signature) throw std::runtime_error("ambiguous compiler-owned static member");
                    signature = &member;
                }
                if (!signature || signature->public_member != fn.exported)
                    throw std::runtime_error("invalid compiler-owned static member signature");
            }
            fn.native_internal = true; // source visibility is not a raw FFI export
        }
        std::unordered_set<std::string> lexical_names;
        for (const auto& param : fn.parameters) lexical_names.insert(param.name);
        std::unordered_map<std::string, std::string> owners;
        std::unordered_map<std::string, const LocalBinding*> arrays;
        for (const auto& parameter : fn.parameters)
            if (!parameter.class_name.empty()) owners.emplace(parameter.name, parameter.class_name);
        std::function<std::string(const Expression&)> nominal = [&](const Expression& expr) -> std::string {
            if (expr.kind == Expression::Kind::Variable) return owners.count(expr.name) ? owners.at(expr.name) : std::string{};
            if (expr.kind != Expression::Kind::Field || !expr.left) return {};
            const auto parent = nominal(*expr.left);
            if (parent.empty() || !classes.count(parent)) return {};
            for (const auto& field : classes.at(parent)->fields) if (field.name == expr.name) return field.class_name;
            return {};
        };
        std::function<void(Expression*)> expression = [&](Expression* expr) {
            if (!expr) return;
            expression(expr->left.get()); expression(expr->right.get());
            expression(expr->condition.get()); expression(expr->condition_lhs.get()); expression(expr->condition_rhs.get());
            expression(expr->when_true.get()); expression(expr->when_false.get());
            for (auto& arg : expr->arguments) expression(arg.get());
            if (expr->kind != Expression::Kind::ArrayCall || !expr->left) return;
            const auto owner = nominal(*expr->left);
            if (owner.empty() && expr->left->kind == Expression::Kind::Variable &&
                    !lexical_names.count(expr->left->name)) {
                const auto type = classes.find(expr->left->name);
                if (type != classes.end()) {
                    const ClassMethod* method = nullptr;
                    for (const auto& candidate : type->second->methods) {
                        if (!candidate.static_member || candidate.name != expr->name ||
                                candidate.arity != expr->arguments.size()) continue;
                        if (method) throw std::runtime_error("ambiguous native static member slot");
                        method = &candidate;
                    }
                    if (!method) throw std::runtime_error("unknown static member or wrong explicit call arity '" + expr->name + "'");
                    if (!method->public_member && fn.method_owner != type->first)
                        throw std::runtime_error("private static member is not accessible");
                    expr->kind = Expression::Kind::Call;
                    expr->name = native_static_member_name(type->first, method->name);
                    expr->left.reset();
                    return;
                }
            }
            if (owner.empty()) return; // array receiver validates separately
            auto cls = classes.find(owner);
            if (cls == classes.end()) throw std::runtime_error("unknown instance method class");
            const ClassMethod* method = nullptr;
            for (const auto& candidate : cls->second->methods) {
                if (candidate.static_member || candidate.name != expr->name || candidate.arity != expr->arguments.size()) continue;
                // The frontend normally rejects duplicate slots. Recheck linked IR:
                // never pick the last slot by declaration order or silently
                // delegate a statically typed method call to runtime lookup.
                if (method) throw std::runtime_error("ambiguous compiler-owned native method slot");
                method = &candidate;
            }
            if (!method) throw std::runtime_error("unknown method or wrong explicit call arity '" + expr->name + "'");
            if (!method->public_member && fn.method_owner != cls->first)
                throw std::runtime_error("private instance method is not accessible");
            auto loan = std::make_unique<Expression>();
            loan->kind = method->mutable_receiver ? Expression::Kind::BorrowMut : Expression::Kind::Borrow;
            loan->offset = expr->offset; loan->left = std::move(expr->left);
            expr->kind = Expression::Kind::Call;
            expr->name = cls->first + "." + method->name;
            if (!expr->argument_names.empty()) expr->argument_names.insert(expr->argument_names.begin(), "");
            expr->arguments.insert(expr->arguments.begin(), std::move(loan));
        };
        std::function<void(Statement&)> statement = [&](Statement& stmt) {
            if (stmt.kind == Statement::Kind::ForEach) {
                auto& iterator = *stmt.branch_local;
                const auto& source = *stmt.expression;
                if (source.kind == Expression::Kind::Variable && arrays.count(source.name)) {
                    const auto& array = *arrays.at(source.name);
                    iterator.class_name = array.array_record_class;
                    iterator.scalar_type = array.array_element_type;
                } else if (source.kind == Expression::Kind::Field && source.left &&
                        !nominal(*source.left).empty()) {
                    const auto& cls = *classes.at(nominal(*source.left));
                    const ClassField* array = nullptr;
                    for (const auto& field : cls.fields) if (field.name == source.name && field.int_array) array = &field;
                    if (!array) throw std::runtime_error("native for-of requires a typed array field");
                    iterator.class_name = array->array_record_class;
                    iterator.scalar_type = array->array_element_type;
                } else throw std::runtime_error("native for-of requires a named lexical array or class array field");
                iterator.record_view = !iterator.class_name.empty();
                expression(stmt.expression.get());
                const auto saved = owners;
                const auto saved_arrays = arrays;
                const auto saved_names = lexical_names;
                lexical_names.insert(iterator.name);
                if (!iterator.class_name.empty()) owners.emplace(iterator.name, iterator.class_name);
                for (auto& child : stmt.then_statements) statement(child);
                owners = saved;
                arrays = saved_arrays;
                lexical_names = saved_names;
                return;
            }
            expression(stmt.expression.get()); expression(stmt.condition.get()); expression(stmt.condition_lhs.get()); expression(stmt.condition_rhs.get());
            expression(stmt.loop_step.get());
            expression(stmt.array_commit_length.get());
            for (auto& item : stmt.array_commit_values) expression(item.get());
            if (stmt.branch_local) {
                expression(stmt.branch_local->initializer.get());
                infer_class_result(*stmt.branch_local);
                lexical_names.insert(stmt.branch_local->name);
                if (!stmt.branch_local->class_name.empty()) owners.emplace(stmt.branch_local->name, stmt.branch_local->class_name);
                if (stmt.branch_local->int_array) arrays.emplace(stmt.branch_local->name, stmt.branch_local.get());
            }
            const auto saved = owners;
            const auto saved_arrays = arrays;
            const auto saved_names = lexical_names;
            for (auto& arm : stmt.then_statements) statement(arm);
            owners = saved;
            arrays = saved_arrays;
            lexical_names = saved_names;
            for (auto& arm : stmt.else_statements) statement(arm);
            owners = saved;
            arrays = saved_arrays;
            lexical_names = saved_names;
        };
        for (auto& local : fn.locals) {
            expression(local.initializer.get());
            for (auto& arg : local.constructor_arguments) expression(arg.get());
            infer_class_result(local);
            lexical_names.insert(local.name);
            if (!local.class_name.empty()) owners.emplace(local.name, local.class_name);
            if (local.int_array) arrays.emplace(local.name, &local);
        }
        for (auto& item : fn.statements) statement(item);
        for (auto& item : fn.caught_throw_defers) statement(item);
        for (auto& guard : fn.early_returns) { expression(guard.condition.get()); expression(guard.lhs.get()); expression(guard.rhs.get()); expression(guard.result.get()); }
        for (auto& send : fn.actor_sends) expression(send.payload.get());
        for (auto& write : fn.actor_field_writes) expression(write.expression.get());
        expression(fn.caught_throw_value.get()); expression(fn.result.get());
    }
}
}
