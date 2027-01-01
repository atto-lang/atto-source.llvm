#pragma once
// Class values without a written type or a name.
//
//   let mut text = new_string();        // new_string returns AttoString
//   const point = new Point(1, 2);
//   return make(3).get(0) + total(make(4));
//
// This pass runs once all functions are known.
//
// Locals: the parser marks every local without a written type as an inferred
// scalar. A local whose value is `new C(...)`, or a call of a function or
// method that returns C, becomes the same binding as
// `let mut C text = new_string();`. `let` and `const` only read the object;
// `let mut` and `val` may change it.
//
// Arguments: `fnc total(C c)` takes a shared loan, so `total(c)` is
// `total(borrow! c)`.
//
// Temporaries: a call of a function may lend a new object directly. A method
// call may not, and neither may an array: `make(3).get(i)` becomes a call of a generated function:
//
//   fnc $with0(int $from0, int $from1): int {
//     let mut C $made0 = make($from0); return $made0.get($from1); }
//
// All arguments are then evaluated before make runs. An argument that stands
// after the object in the source must therefore be a literal, a name or a loan;
// otherwise the expression is left as it is, and refused later.
#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "oreslang/frontend/ArraySignatures.hpp"
#include "oreslang/frontend/Parser.hpp"

namespace oreslang::inferred_owners {

class Lowering {
public:
    explicit Lowering(Program& program) : program_(program) {
        for (const auto& cls : program.classes) declared_.emplace(cls.name, &cls);
        for (const auto& fn : program.functions)
            functions_.emplace(key(fn.name, fn.parameters.size()), signature(fn));
        Parameter array, index; // xs.get(i)
        array.int_array = true;
        array.mode = Parameter::Mode::Borrow;
        Signature get;
        get.parameters = {array, index};
        functions_.emplace(key(std::string(array_signatures::kClass) + ".get", 2), std::move(get));
    }

    void run() {
        for (auto& fn : program_.functions) function(fn);
        for (auto& actor : program_.actors) {
            function(actor.on_message);
            if (actor.on_start) function(*actor.on_start);
        }
        for (auto& fn : generated_) program_.functions.push_back(std::move(fn));
    }

private:
    using K = Expression::Kind;
    using Expr = std::unique_ptr<Expression>;
    // What a call needs to know; the functions themselves move while the pass runs.
    struct Signature {
        std::vector<Parameter> parameters;
        bool returns_void = false;
        ScalarType return_type = ScalarType::I64;
        std::string pending_return_type_alias, return_class, return_sum;
    };
    Program& program_;
    std::unordered_map<std::string, const ClassDecl*> declared_;
    std::unordered_map<std::string, Signature> functions_; // by name/arity
    std::unordered_map<std::string, std::string> classes_; // visible name -> class, or empty
    std::vector<Function> generated_;

    static Signature signature(const Function& fn) {
        return {fn.parameters, fn.returns_void, fn.return_type,
            fn.pending_return_type_alias, fn.return_class, fn.return_sum};
    }
    static std::string key(const std::string& name, std::size_t arity) {
        return name + "/" + std::to_string(arity);
    }
    static Expr node(K kind, std::size_t offset) {
        auto out = std::make_unique<Expression>();
        out->kind = kind;
        out->offset = out->member_offset = offset;
        return out;
    }
    static Expr name(const std::string& text, std::size_t offset) {
        auto out = node(K::Variable, offset);
        out->name = text;
        return out;
    }

    // The function that a call or a method call of an object runs.
    const Signature* called(const Expression& value) const {
        std::string target = value.name;
        std::size_t arity = value.arguments.size();
        if (value.kind == K::ArrayCall && value.left) {
            const auto owner = class_of(*value.left);
            if (owner.empty()) return nullptr;
            target = owner + "." + target;
            ++arity; // self
        } else if (value.kind != K::Call) {
            return nullptr;
        }
        const auto found = functions_.find(key(target, arity));
        return found == functions_.end() ? nullptr : &found->second;
    }
    std::string class_of(const Expression& value) const {
        if (value.kind == K::RecordConstruct) return value.name;
        if (value.kind == K::Variable) {
            const auto found = classes_.find(value.name);
            return found == classes_.end() ? std::string{} : found->second;
        }
        const auto* target = called(value);
        return target ? target->return_class : std::string{};
    }

    // --- Locals -----------------------------------------------------------

    bool infer(LocalBinding& binding) const {
        if (!binding.inferred_scalar || !binding.initializer || binding.initializer->kind == K::Variable) return false;
        auto type = class_of(*binding.initializer);
        if (type.empty()) return false;
        binding.class_name = std::move(type);
        binding.inferred_scalar = false;
        // `let` alone lets a scalar be assigned, but not an object be changed.
        binding.owner_mutable = binding.assignable ? binding.declared_mut
            : binding.owner_mutable || binding.inferred_val_referent;
        binding.assignable = false;
        return true;
    }
    bool local(LocalBinding& binding) {
        if (binding.initializer) expression(binding.initializer);
        for (auto& argument : binding.constructor_arguments) if (argument) expression(argument);
        const bool changed = infer(binding);
        classes_[binding.name] = binding.class_name; // hides an outer local, too
        return changed;
    }
    void function(Function& fn) {
        classes_.clear();
        for (const auto& parameter : fn.parameters) classes_[parameter.name] = parameter.class_name;
        for (auto& binding : fn.locals) {
            if (!local(binding)) continue;
            if (binding.initializer->kind == K::RecordConstruct) {
                binding.constructor_arguments = std::move(binding.initializer->arguments);
                binding.initializer.reset();
                binding.new_class = true;
            } else {
                binding.record_view = true;
            }
        }
        for (auto& guard : fn.early_returns)
            for (auto* child : {&guard.condition, &guard.lhs, &guard.rhs, &guard.result}) if (*child) expression(*child);
        for (auto& item : fn.statements) statement(item);
        for (auto& item : fn.caught_throw_defers) statement(item);
        if (fn.caught_throw_value) expression(fn.caught_throw_value);
        if (fn.result) expression(fn.result);
    }
    void block(std::vector<Statement>& body) {
        const auto outer = classes_;
        for (auto& child : body) statement(child);
        classes_ = outer;
    }
    void statement(Statement& item) {
        const auto visible = classes_;
        const bool scoped = item.kind == Statement::Kind::ScopedLocal;
        if (item.branch_local && local(*item.branch_local) && scoped) item.branch_local->record_view = true;
        for (auto* child : {&item.expression, &item.condition, &item.condition_lhs, &item.condition_rhs,
                &item.loop_step, &item.array_commit_length}) if (*child) expression(*child);
        for (auto& value : item.array_commit_values) if (value) expression(value);
        block(item.then_statements);
        block(item.else_statements);
        if (!scoped) classes_ = visible; // a loop's own variable
    }

    // --- Loans and temporaries --------------------------------------------

    void expression(Expr& expr) {
        for (auto* child : {&expr->left, &expr->right, &expr->condition, &expr->condition_lhs, &expr->condition_rhs,
                &expr->when_true, &expr->when_false}) if (*child) expression(*child);
        for (auto* group : {&expr->arguments, &expr->recur_initializers, &expr->recur_predicates,
                &expr->recur_results, &expr->recur_updates})
            for (auto& item : *group) if (item) expression(item);
        lend(*expr);
        name_temporaries(expr);
    }
    static const Parameter* parameter_of(const Signature& target, const Expression& call, std::size_t index) {
        const std::size_t self = call.kind == K::ArrayCall ? 1 : 0;
        if (index < call.argument_names.size() && !call.argument_names[index].empty()) {
            for (std::size_t i = self; i < target.parameters.size(); ++i)
                if (target.parameters[i].name == call.argument_names[index]) return &target.parameters[i];
            return nullptr;
        }
        return index + self < target.parameters.size() ? &target.parameters[index + self] : nullptr;
    }
    // `total(c)` is `total(borrow! c)`, and an array literal is lent as it stands.
    void lend(Expression& call) const {
        const auto* target = called(call);
        if (!target) return;
        for (std::size_t i = 0; i < call.arguments.size(); ++i) {
            auto& argument = call.arguments[i];
            const auto* parameter = parameter_of(*target, call, i);
            if (parameter && parameter->int_array && argument->kind == K::Call &&
                    argument->name.rfind(array_signatures::kLiteral, 0) == 0) {
                argument->kind = K::ArrayConstruct;
                argument->name = "int";
                argument->array_literal = true;
                argument->argument_names.clear();
                continue;
            }
            // Before temporaries are named, so that pass sees the write.
            if (parameter && lends_for_writing(*argument, *parameter)) argument->kind = K::BorrowMut;
            if (!parameter || parameter->mode != Parameter::Mode::Borrow || parameter->class_name.empty() ||
                    argument->kind != K::Variable ||
                    class_of(*argument) != parameter->class_name) continue;
            auto loan = node(K::Borrow, argument->offset);
            loan->left = std::move(argument);
            argument = std::move(loan);
        }
    }
    bool temporary(const Expression* value) const {
        return value && value->kind != K::Variable && !class_of(*value).empty();
    }

    // The generated function while it is being put together.
    struct Wrapper {
        Function fn;
        std::vector<Expr> arguments;
        std::unordered_set<std::string> changed; // names lent for writing so far
        bool made = false;
    };
    // The names an argument reads, or false when it may do more than read.
    static bool reads(const Expression& expr, std::vector<std::string>& names) {
        switch (expr.kind) {
            case K::Integer: case K::Boolean: case K::String: return true;
            case K::Variable: names.push_back(expr.name); return true;
            case K::Field: case K::Borrow: case K::BorrowMut: return expr.left && reads(*expr.left, names);
            default: return false;
        }
    }
    static bool can_pass(const Parameter& parameter, const Wrapper& out, const Expression& value) {
        if (!parameter.generic_type.empty() || !parameter.structural_contract.empty() ||
                parameter.passing != Parameter::Passing::Automatic) return false;
        if (!out.made) return true;
        std::vector<std::string> names;
        return reads(value, names) && std::none_of(names.begin(), names.end(),
            [&](const std::string& item) { return out.changed.count(item) != 0; });
    }
    // Replaces `value` by a parameter of the generated function.
    static bool pass(const Parameter& like, Expr& value, Wrapper& out) {
        if (!can_pass(like, out, *value)) return false;
        Parameter parameter = like;
        parameter.name = "$from" + std::to_string(out.fn.parameters.size());
        auto inside = name(parameter.name, value->offset);
        if (value->kind == K::Borrow || value->kind == K::BorrowMut) {
            if (value->kind == K::BorrowMut && value->left->kind == K::Variable) out.changed.insert(value->left->name);
            auto loan = node(value->kind, value->offset);
            loan->left = std::move(inside);
            inside = std::move(loan);
        }
        out.fn.parameters.push_back(std::move(parameter));
        out.arguments.push_back(std::move(value));
        value = std::move(inside);
        return true;
    }
    bool pass_receiver(Expr& receiver, const Signature& target, Wrapper& out) const {
        if (receiver->kind != K::Variable || target.parameters.empty()) return false;
        const auto& self = target.parameters.front();
        auto loan = node(self.mode == Parameter::Mode::BorrowMut ? K::BorrowMut : K::Borrow, receiver->offset);
        loan->left = std::move(receiver);
        const bool passed = pass(self, loan, out);
        receiver = std::move(loan->left); // the method call lends it again
        return passed;
    }
    // Gives the object that `value` makes a name inside the generated function.
    bool make(Expr& value, Wrapper& out) const {
        LocalBinding binding;
        binding.offset = value->offset;
        binding.class_name = class_of(*value);
        binding.owner_mutable = true;
        if (value->kind == K::RecordConstruct) {
            const auto found = declared_.find(value->name);
            if (found == declared_.end() || found->second->constructor_parameters.size() != value->arguments.size())
                return false;
            const auto& cls = *found->second;
            for (std::size_t i = 0; i < value->arguments.size(); ++i) {
                for (const auto& field : cls.fields)
                    if (field.constructor_argument && field.name == cls.constructor_parameters[i] &&
                            (field.int_array || !field.class_name.empty() || !field.sum_type.empty())) return false;
                Parameter parameter;
                parameter.scalar_type = cls.constructor_parameter_types[i];
                if (!pass(parameter, value->arguments[i], out)) return false;
            }
            binding.new_class = true;
            binding.constructor_arguments = std::move(value->arguments);
        } else {
            const auto* target = called(*value);
            if (!target) return false;
            if (value->kind == K::ArrayCall && !pass_receiver(value->left, *target, out)) return false;
            for (std::size_t i = 0; i < value->arguments.size(); ++i) {
                const auto* parameter = parameter_of(*target, *value, i);
                if (!parameter || !pass(*parameter, value->arguments[i], out)) return false;
            }
            binding.record_view = true;
            binding.initializer = std::move(value);
        }
        binding.name = "$made" + std::to_string(out.fn.locals.size());
        value = name(binding.name, binding.offset);
        out.fn.locals.push_back(std::move(binding));
        out.made = true;
        return true;
    }
    // A parameter that can receive an owner gets the new object itself.
    static bool lent(const Expression& argument, const Parameter& parameter) {
        return parameter.mode == Parameter::Mode::Borrow && !parameter.receives_owner && (parameter.int_array || !parameter.class_name.empty()) &&
            argument.kind != K::BorrowMut;
    }
    static Expr copy(const Expression& expr) {
        auto out = node(expr.kind, expr.offset);
        out->name = expr.name;
        out->integer = expr.integer;
        out->boolean = expr.boolean;
        out->member_offset = expr.member_offset;
        out->argument_names = expr.argument_names;
        if (expr.left) out->left = copy(*expr.left);
        for (const auto& argument : expr.arguments) out->arguments.push_back(copy(*argument));
        return out;
    }
    static bool can_copy(const Expression& expr) {
        switch (expr.kind) {
            case K::Integer: case K::Boolean: case K::String: case K::Variable: case K::Field:
            case K::Borrow: case K::BorrowMut: case K::Call: case K::ArrayCall: case K::RecordConstruct: break;
            default: return false;
        }
        return (!expr.left || can_copy(*expr.left)) && std::all_of(expr.arguments.begin(), expr.arguments.end(),
            [](const Expr& argument) { return argument && can_copy(*argument); });
    }

    void name_temporaries(Expr& expr) {
        const bool field = expr->kind == K::Field && temporary(expr->left.get());
        const auto* target = field ? nullptr : called(*expr);
        bool found = field || (target && expr->kind == K::ArrayCall && temporary(expr->left.get()));
        if (target)
            for (std::size_t i = 0; !found && i < expr->arguments.size(); ++i) {
                const auto* parameter = parameter_of(*target, *expr, i);
                const auto& argument = *expr->arguments[i];
                found = parameter && lent(argument, *parameter) &&
                    (parameter->int_array || expr->kind == K::ArrayCall) && temporary(argument.kind == K::Borrow ? argument.left.get() : &argument);
            }
        if (!found) return;
        Wrapper out;
        out.fn.offset = expr->offset;
        out.fn.name = "$with" + std::to_string(generated_.size());
        // Work on a copy: an expression that cannot be moved stays unchanged.
        if (!can_copy(*expr)) return;
        auto inside = copy(*expr);
        if (field) {
            const auto type = class_of(*inside->left);
            if (type == array_signatures::kClass) {
                if (inside->name != "size") return;
            } else {
                const auto found_class = declared_.find(type);
                if (found_class == declared_.end()) return;
                const auto& fields = found_class->second->fields;
                const auto member = std::find_if(fields.begin(), fields.end(),
                    [&](const ClassField& item) { return item.name == inside->name; });
                if (member == fields.end() || member->int_array || !member->class_name.empty()) return;
                out.fn.return_type = member->scalar_type;
                out.fn.return_sum = member->sum_type;
            }
            if (!make(inside->left, out)) return;
        } else {
            out.fn.return_type = target->return_type;
            out.fn.return_class = target->return_class;
            out.fn.return_sum = target->return_sum;
            out.fn.pending_return_type_alias = target->pending_return_type_alias;
            const Signature runs = *target;
            if (inside->kind == K::ArrayCall &&
                    !(temporary(inside->left.get()) ? make(inside->left, out) : pass_receiver(inside->left, runs, out)))
                return;
            for (std::size_t i = 0; i < inside->arguments.size(); ++i) {
                auto& argument = inside->arguments[i];
                const auto* parameter = parameter_of(runs, *inside, i);
                if (!parameter) return;
                auto& object = argument->kind == K::Borrow ? argument->left : argument;
                if (!lent(*argument, *parameter) || !temporary(object.get())) {
                    if (!pass(*parameter, argument, out)) return;
                    continue;
                }
                if (!make(object, out)) return;
                if (argument->kind != K::Borrow) {
                    auto loan = node(K::Borrow, argument->offset);
                    loan->left = std::move(argument);
                    argument = std::move(loan);
                }
            }
        }
        if (target && target->returns_void) {
            Statement effect;
            effect.kind = Statement::Kind::Call;
            effect.offset = inside->offset;
            effect.expression = std::move(inside);
            out.fn.statements.push_back(std::move(effect));
            inside = node(K::Integer, expr->offset);
        }
        out.fn.result = std::move(inside);
        auto call = node(K::Call, expr->offset);
        call->name = out.fn.name;
        call->arguments = std::move(out.arguments);
        call->argument_names.assign(call->arguments.size(), {});
        functions_.emplace(key(out.fn.name, out.fn.parameters.size()), signature(out.fn));
        generated_.push_back(std::move(out.fn));
        expr = std::move(call);
    }
};

inline void lower(Program& program) { Lowering(program).run(); }

}  // namespace oreslang::inferred_owners
