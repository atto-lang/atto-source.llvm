#pragma once
// Struct values written `Point{x: 1, y: 2}`.
//
// `define struct Point as int x; int y; end` is stored as a class whose fields
// are all public and whose constructor takes them in declaration order. The
// parser keeps the field names of a literal, because the struct may be declared
// in another file. This pass runs once all files are linked: it checks the
// names and puts the values in declaration order.
//
// Values run in the order they are constructed, so a literal may name its fields
// in another order only when each value is a plain literal or name.
#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "oreslang/frontend/Parser.hpp"

namespace oreslang::struct_literals {

class Lowering {
public:
    explicit Lowering(Program& program) : program_(program) {
        for (const auto& cls : program.classes) classes_.emplace(cls.name, &cls);
    }

    void run() {
        for (auto& fn : program_.functions) function(fn);
        for (auto& actor : program_.actors) {
            for (auto& field : actor.fields) local(field);
            function(actor.on_message);
            if (actor.on_start) function(*actor.on_start);
        }
    }

private:
    using K = Expression::Kind;
    Program& program_;
    std::unordered_map<std::string, const ClassDecl*> classes_;
    std::size_t next_ = 0;

    [[noreturn]] static void fail(const std::string& reason, std::size_t offset) {
        throw std::runtime_error(reason + " at byte " + std::to_string(offset));
    }
    // Linked names start with their file's prefix.
    static std::string source_name(const std::string& name) {
        return name.substr(name.rfind('.') + 1);
    }
    static bool plain(const Expression& value) {
        return value.kind == K::Integer || value.kind == K::Boolean || value.kind == K::String ||
            value.kind == K::Variable ||
            (value.kind == K::Negate && value.left && value.left->kind == K::Integer);
    }

    void not_new(const std::string& name, std::size_t offset) const {
        const auto found = classes_.find(name);
        if (found != classes_.end() && found->second->is_struct)
            fail("E_TYPE: write struct '" + source_name(name) + "' as " + source_name(name) +
                 "{field: value}, not with 'new'", offset);
    }

    void literal(Expression& expr) const {
        const auto name = source_name(expr.name);
        const auto found = classes_.find(expr.name);
        if (found == classes_.end()) fail("E_UNBOUND: unknown struct '" + name + "'", expr.offset);
        if (!found->second->is_struct)
            fail("E_TYPE: '" + name + "' is a class; construct it with 'new'", expr.offset);
        const auto& fields = found->second->fields;
        std::vector<std::unique_ptr<Expression>> ordered(fields.size());
        bool in_order = true;
        for (std::size_t i = 0; i < expr.arguments.size(); ++i) {
            const auto& label = expr.argument_names[i];
            const auto field = std::find_if(fields.begin(), fields.end(),
                [&](const ClassField& item) { return item.name == label; });
            if (field == fields.end())
                fail("E_SHAPE: struct '" + name + "' has no field '" + label + "'", expr.offset);
            const auto index = static_cast<std::size_t>(field - fields.begin());
            if (ordered[index])
                fail("E_DUPLICATE: field '" + label + "' of struct '" + name + "' is given twice", expr.offset);
            in_order = in_order && index == i;
            ordered[index] = std::move(expr.arguments[i]);
        }
        for (std::size_t i = 0; i < fields.size(); ++i)
            if (!ordered[i])
                fail("E_SHAPE: struct '" + name + "' needs a value for field '" + fields[i].name + "'",
                     expr.offset);
        if (!in_order && !std::all_of(ordered.begin(), ordered.end(),
                [](const auto& value) { return plain(*value); }))
            fail("E_UNSUPPORTED: computed values of struct '" + name +
                 "' must be written in the order its fields are declared", expr.offset);
        expr.arguments = std::move(ordered);
        expr.argument_names.clear();
        expr.struct_literal = false;
    }

    void expression(Expression* expr) const {
        if (!expr) return;
        for (auto* child : {expr->left.get(), expr->right.get(), expr->condition.get(),
                expr->condition_lhs.get(), expr->condition_rhs.get(), expr->when_true.get(), expr->when_false.get()})
            expression(child);
        for (auto* group : {&expr->arguments, &expr->recur_initializers, &expr->recur_predicates,
                &expr->recur_results, &expr->recur_updates})
            for (auto& item : *group) expression(item.get());
        if (expr->kind != K::RecordConstruct) return;
        if (expr->struct_literal) literal(*expr);
        else not_new(expr->name, expr->offset);
    }
    void local(LocalBinding& binding) const {
        if (binding.new_class) not_new(binding.class_name, binding.offset);
        expression(binding.initializer.get());
        for (auto& argument : binding.constructor_arguments) expression(argument.get());
    }

    // An object built in place takes only pure arguments. When a value is
    // computed, every value that is not a literal gets its own local first, so
    // all of them still run once and in order.
    void compute_first(Expression& made, std::vector<LocalBinding>& locals) {
        if (std::all_of(made.arguments.begin(), made.arguments.end(),
                [](const auto& value) { return plain(*value); })) return;
        const auto& types = classes_.at(made.name)->constructor_parameter_types;
        for (std::size_t i = 0; i < made.arguments.size(); ++i) {
            auto& value = made.arguments[i];
            if (plain(*value) && value->kind != K::Variable) continue;
            LocalBinding once;
            once.offset = value->offset;
            once.name = "$field" + std::to_string(next_++);
            once.scalar_type = types[i];
            auto read = std::make_unique<Expression>();
            read->kind = K::Variable;
            read->offset = value->offset;
            read->name = once.name;
            once.initializer = std::move(value);
            value = std::move(read);
            locals.push_back(std::move(once));
        }
    }

    void function(Function& fn) {
        std::vector<LocalBinding> locals;
        for (auto& item : fn.locals) {
            const bool written = item.initializer && item.initializer->struct_literal;
            local(item);
            if (written) compute_first(*item.initializer, locals);
            locals.push_back(std::move(item));
            auto& binding = locals.back();
            if (!written || binding.class_name.empty()) continue;
            // `let mut Point p = Point{...};` is built in place like `new C(...)`.
            if (binding.class_name != binding.initializer->name)
                fail("E_TYPE: '" + binding.name + "' is declared as '" + source_name(binding.class_name) +
                     "' but its value is a '" + source_name(binding.initializer->name) + "'",
                     binding.initializer->offset);
            binding.constructor_arguments = std::move(binding.initializer->arguments);
            binding.initializer.reset();
            binding.new_class = true;
        }
        fn.locals = std::move(locals);
        for (auto& item : fn.statements) statement(item);
        for (auto& item : fn.caught_throw_defers) statement(item);
        for (auto& guard : fn.early_returns)
            for (auto* child : {&guard.condition, &guard.lhs, &guard.rhs, &guard.result}) expression(child->get());
        for (auto& send : fn.actor_sends) expression(send.payload.get());
        for (auto& write : fn.actor_field_writes) expression(write.expression.get());
        expression(fn.caught_throw_value.get());
        expression(fn.result.get());
    }
    void statement(Statement& item) const {
        if (item.branch_local) local(*item.branch_local);
        for (auto* child : {item.expression.get(), item.condition.get(), item.condition_lhs.get(),
                item.condition_rhs.get(), item.loop_step.get(), item.array_commit_length.get()})
            expression(child);
        for (auto& value : item.array_commit_values) expression(value.get());
        for (auto& child : item.then_statements) statement(child);
        for (auto& child : item.else_statements) statement(child);
    }
};

inline void lower(Program& program) { Lowering(program).run(); }

}  // namespace oreslang::struct_literals
