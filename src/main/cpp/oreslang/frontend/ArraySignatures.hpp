#pragma once
// Functions that return Array<int>.
//
// A result of type Array<int> uses the compiler-owned class named
// `Array<int>` (no source name can contain '<'):
//
//   class Array<int> { pub let mut Array<int> items = new Array<int>(); }
//
// Returning an array is then an ordinary owned class result, with the same
// ownership checks and cleanup. Array parameters are native array loans.
//
// `text.codepoints()` is a call of a generated function too:
// `$codepoints(String): Array<int>`.
//
// An array literal `[a, b]` is a call of a generated function that makes the
// array: `$array_of_2(int, int): Array<int>`.
//
// The parser gives such results that class name. This pass adds the class,
// stores each local array that is returned in it, and turns `xs.add(v)` into
// `xs.items.add(v)` and `total(xs)` into `total(borrow! xs.items)` for those
// names. A program that returns no Array<int> is left as it was.
#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "oreslang/frontend/Parser.hpp"

namespace oreslang::array_signatures {

inline constexpr const char* kClass = "Array<int>";
inline constexpr const char* kItems = "items";
inline constexpr const char* kLiteral = "$array_of_";
inline constexpr const char* kCodepoints = "$codepoints";
inline constexpr const char* kAddCodepoints = "add$codepoints"; // xs.add$codepoints(text)

class Lowering {
public:
    explicit Lowering(Program& program) : program_(program) {}

    // Adds the functions behind array literals and `text.codepoints()`.
    void generate() {
        // A class may declare its own codepoints(); then the name means that method.
        const bool taken = std::any_of(program_.classes.begin(), program_.classes.end(), [](const ClassDecl& cls) {
            return std::any_of(cls.methods.begin(), cls.methods.end(),
                [](const ClassMethod& method) { return method.name == "codepoints"; });
        });
        const auto visit = [&](std::unique_ptr<Expression>& expr) { made(*expr, !taken); };
        for (auto& fn : program_.functions) everything(fn, [](LocalBinding&) {}, visit);
        for (const auto size : literals_) program_.functions.push_back(maker(size));
        if (codepoints_) program_.functions.push_back(codepoints());
    }

    void run() {
        const bool used = std::any_of(program_.functions.begin(), program_.functions.end(),
            [](const Function& fn) { return fn.return_class == kClass; });
        if (!used) return;
        for (auto& fn : program_.functions) function(fn);
        ClassField items;
        items.name = kItems;
        items.public_member = items.int_array = items.mutable_referent = true;
        ClassDecl cls;
        cls.name = kClass;
        cls.exported = true;
        cls.fields.push_back(std::move(items));
        program_.classes.push_back(std::move(cls));
    }

private:
    using K = Expression::Kind;
    Program& program_;
    std::set<std::size_t> literals_; // lengths of the array literals in use
    bool codepoints_ = false; // `text.codepoints()` is used
    std::unordered_set<std::string> candidates_; // local arrays of this function
    std::unordered_set<std::string> held_; // names stored in the class

    template <typename Visit>
    static void children(Expression& expr, Visit&& visit) {
        for (auto* child : {&expr.left, &expr.right, &expr.condition, &expr.condition_lhs, &expr.condition_rhs,
                &expr.when_true, &expr.when_false}) if (*child) visit(*child);
        for (auto* group : {&expr.arguments, &expr.recur_initializers, &expr.recur_predicates,
                &expr.recur_results, &expr.recur_updates})
            for (auto& item : *group) if (item) visit(item);
    }
    template <typename Visit>
    static void expressions(LocalBinding& binding, Visit&& visit) {
        if (binding.initializer) visit(binding.initializer);
        for (auto& argument : binding.constructor_arguments) if (argument) visit(argument);
    }
    // `binding` sees each block-scoped local, `visit` each outermost expression.
    template <typename Binding, typename Visit>
    static void statement(Statement& item, Binding&& binding, Visit&& visit) {
        if (item.branch_local) {
            if (item.kind == Statement::Kind::ScopedLocal) binding(*item.branch_local);
            expressions(*item.branch_local, visit);
        }
        for (auto* child : {&item.expression, &item.condition, &item.condition_lhs, &item.condition_rhs,
                &item.loop_step, &item.array_commit_length}) if (*child) visit(*child);
        for (auto& value : item.array_commit_values) if (value) visit(value);
        for (auto& child : item.then_statements) statement(child, binding, visit);
        for (auto& child : item.else_statements) statement(child, binding, visit);
    }
    template <typename Binding, typename Visit>
    static void everything(Function& fn, Binding&& binding, Visit&& visit) {
        for (auto& item : fn.locals) { binding(item); expressions(item, visit); }
        for (auto& item : fn.statements) statement(item, binding, visit);
        for (auto& item : fn.caught_throw_defers) statement(item, binding, visit);
        for (auto& guard : fn.early_returns)
            for (auto* child : {&guard.condition, &guard.lhs, &guard.rhs, &guard.result}) if (*child) visit(*child);
        if (fn.caught_throw_value) visit(fn.caught_throw_value);
        if (fn.result) visit(fn.result);
    }

    void made(Expression& expr, bool text) {
        children(expr, [&](std::unique_ptr<Expression>& child) { made(*child, text); });
        if (expr.kind == K::Call && expr.name.rfind(kLiteral, 0) == 0) literals_.insert(expr.arguments.size());
        if (expr.kind == K::Call && expr.name == kCodepoints) codepoints_ = true; // of a literal
        if (text && expr.kind == K::ArrayCall && expr.name == "codepoints" && expr.left && expr.arguments.empty()) {
            expr.kind = K::Call;
            expr.name = kCodepoints;
            expr.arguments.push_back(std::move(expr.left));
            expr.argument_names.assign(1, {});
            codepoints_ = true;
        }
    }
    static std::unique_ptr<Expression> name(const std::string& text) {
        auto out = std::make_unique<Expression>();
        out->kind = K::Variable;
        out->name = text;
        return out;
    }
    // fnc $array_of_2(int $value0, int $value1): Array<int> {
    //   let mut Array<int> $made = new Array<int>(); $made.add($value0); $made.add($value1); return $made; }
    static Function maker(std::size_t size) {
        return fill(kLiteral + std::to_string(size), size, ScalarType::I64, "add");
    }
    // fnc $codepoints(String $value0): Array<int> {
    //   let mut Array<int> $made = new Array<int>(); $made.add$codepoints($value0); return $made; }
    static Function codepoints() { return fill(kCodepoints, 1, ScalarType::String, kAddCodepoints); }
    static Function fill(const std::string& called, std::size_t parameters, ScalarType type, const char* effect) {
        Function fn;
        fn.name = called;
        fn.return_class = kClass;
        LocalBinding made;
        made.name = "$made";
        made.int_array = made.owner_mutable = true;
        fn.locals.push_back(std::move(made));
        for (std::size_t i = 0; i < parameters; ++i) {
            Parameter value;
            value.name = "$value" + std::to_string(i);
            value.scalar_type = type;
            LocalBinding add;
            add.name = "$effect" + std::to_string(i);
            add.initializer = std::make_unique<Expression>();
            add.initializer->kind = K::ArrayCall;
            add.initializer->name = effect;
            add.initializer->left = name("$made");
            add.initializer->arguments.push_back(name(value.name));
            add.initializer->argument_names.emplace_back();
            fn.locals.push_back(std::move(add));
            fn.parameters.push_back(std::move(value));
        }
        fn.result = name("$made");
        return fn;
    }

    static const std::string* loaned_name(const Expression& expr) {
        const Expression* place = &expr;
        if ((place->kind == K::Borrow || place->kind == K::BorrowMut || place->kind == K::Take) && place->left)
            place = place->left.get();
        return place->kind == K::Variable ? &place->name : nullptr;
    }
    static bool plain_int_array(const LocalBinding& binding) {
        return binding.int_array && !binding.initializer && binding.array_record_class.empty() &&
            binding.array_element_type == ScalarType::I64;
    }

    void hold(const Expression* value) {
        const auto* name = value ? loaned_name(*value) : nullptr;
        if (name && candidates_.count(*name)) held_.insert(*name);
    }
    void returned(const Statement& item) {
        if (item.kind == Statement::Kind::Return) hold(item.expression.get());
        for (const auto& child : item.then_statements) returned(child);
        for (const auto& child : item.else_statements) returned(child);
    }

    void function(Function& fn) {
        candidates_.clear();
        held_.clear();
        everything(fn, [&](LocalBinding& binding) {
            if (plain_int_array(binding)) candidates_.insert(binding.name);
            if (binding.class_name == kClass) held_.insert(binding.name);
        }, [](std::unique_ptr<Expression>&) {});
        if (fn.return_class == kClass) {
            // Returning an owner already moves it: `return take! xs` is `return xs`.
            untake(fn.result);
            for (auto& guard : fn.early_returns) untake(guard.result);
            for (auto& item : fn.statements) untake_returns(item);
            hold(fn.result.get());
            for (const auto& guard : fn.early_returns) hold(guard.result.get());
            for (const auto& item : fn.statements) returned(item);
        }
        for (auto& binding : fn.locals) if (plain_int_array(binding) && held_.count(binding.name)) {
            into_class(binding);
            binding.new_class = true;
        }
        everything(fn, [&](LocalBinding& binding) {
            if (!plain_int_array(binding) || !held_.count(binding.name)) return;
            into_class(binding);
            binding.record_view = true;
            binding.initializer = std::make_unique<Expression>();
            binding.initializer->kind = K::RecordConstruct;
            binding.initializer->offset = binding.offset;
            binding.initializer->name = kClass;
        }, [&](std::unique_ptr<Expression>& expr) { use(expr); });
        for (auto& item : fn.statements) iterate(item);
    }
    void iterate(Statement& item) {
        if (item.kind == Statement::Kind::ForEach && held(item.expression.get())) select_items(item.expression);
        for (auto& child : item.then_statements) iterate(child);
        for (auto& child : item.else_statements) iterate(child);
    }
    static void untake(std::unique_ptr<Expression>& value) {
        if (!value || value->kind != K::Take || !value->left || value->left->kind != K::Variable) return;
        auto owner = std::move(value->left);
        value = std::move(owner);
    }
    static void untake_returns(Statement& item) {
        if (item.kind == Statement::Kind::Return) untake(item.expression);
        for (auto& child : item.then_statements) untake_returns(child);
        for (auto& child : item.else_statements) untake_returns(child);
    }
    static void into_class(LocalBinding& binding) {
        binding.int_array = binding.assignable = false;
        binding.class_name = kClass;
    }
    bool held(const Expression* expr) const {
        return expr && expr->kind == K::Variable && held_.count(expr->name);
    }
    static void select_items(std::unique_ptr<Expression>& place) {
        auto field = std::make_unique<Expression>();
        field->kind = K::Field;
        field->offset = field->member_offset = place->offset;
        field->name = kItems;
        field->left = std::move(place);
        place = std::move(field);
    }
    void use(std::unique_ptr<Expression>& expr) {
        // `self.bytes = take! xs` moves the array itself, not the class around it.
        const bool selected = (expr->kind == K::ArrayCall || expr->kind == K::Field || expr->kind == K::Take ||
            expr->kind == K::Borrow || expr->kind == K::BorrowMut) && held(expr->left.get());
        if (selected) select_items(expr->left);
        if (expr->kind == K::Call || expr->kind == K::ArrayCall)
            for (auto& argument : expr->arguments) {
                if (!held(argument.get())) continue;
                // `f(xs)` is `f(borrow! xs)`.
                auto loan = std::make_unique<Expression>();
                loan->kind = K::Borrow;
                loan->offset = argument->offset;
                loan->left = std::move(argument);
                argument = std::move(loan);
            }
        children(*expr, [&](std::unique_ptr<Expression>& child) {
            if (selected && &child == &expr->left) return;
            use(child);
        });
    }
};

inline void generate(Program& program) { Lowering(program).generate(); }
inline void lower(Program& program) { Lowering(program).run(); }

}  // namespace oreslang::array_signatures
