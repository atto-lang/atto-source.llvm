#pragma once

#include "oreslang/frontend/Parser.hpp"

#include <string>
#include <unordered_set>
#include <vector>

// Visits every expression under a syntax tree node, in no particular order.
// Each child list of Expression, LocalBinding, Statement and Function is named
// here once, so that an ownership rule cannot miss a place where a name is used.
namespace oreslang::ast_names {

template <typename Visit>
void visit(const Expression& e, Visit& seen) {
    seen(e);
    for (const auto* child : {&e.left, &e.right, &e.condition, &e.condition_lhs, &e.condition_rhs,
                              &e.when_true, &e.when_false})
        if (*child) visit(**child, seen);
    for (const auto* list : {&e.arguments, &e.recur_initializers, &e.recur_predicates,
                             &e.recur_results, &e.recur_updates})
        for (const auto& child : *list)
            if (child) visit(*child, seen);
}

template <typename Visit>
void visit(const LocalBinding& local, Visit& seen) {
    if (local.initializer) visit(*local.initializer, seen);
    for (const auto& argument : local.constructor_arguments)
        if (argument) visit(*argument, seen);
}

template <typename Visit>
void visit(const Statement& s, Visit& seen) {
    if (s.branch_local) visit(*s.branch_local, seen);
    for (const auto* child : {&s.expression, &s.loop_step, &s.array_commit_length, &s.condition,
                              &s.condition_lhs, &s.condition_rhs})
        if (*child) visit(**child, seen);
    for (const auto& value : s.array_commit_values)
        if (value) visit(*value, seen);
    for (const auto& child : s.then_statements) visit(child, seen);
    for (const auto& child : s.else_statements) visit(child, seen);
}

template <typename Visit>
void visit(const Function& fn, Visit& seen) {
    for (const auto& local : fn.locals) visit(local, seen);
    for (const auto* body : {&fn.statements, &fn.caught_throw_defers})
        for (const auto& s : *body) visit(s, seen);
    for (const auto& guard : fn.early_returns)
        for (const auto* child : {&guard.condition, &guard.lhs, &guard.rhs, &guard.result})
            if (*child) visit(**child, seen);
    for (const auto* child : {&fn.caught_throw_value, &fn.result})
        if (*child) visit(**child, seen);
}

using Names = std::unordered_set<std::string>;

/** Adds each name that can refer to a local. A name too many only keeps a loan longer. */
inline void add_names(const Expression& e, Names& names) {
    auto seen = [&](const Expression& item) {
        names.insert(item.name);
        names.insert(item.console_receiver);
    };
    visit(e, seen);
}
inline void add_names(const LocalBinding& local, Names& names) {
    names.insert(local.move_source);
    if (local.initializer) add_names(*local.initializer, names);
    for (const auto& argument : local.constructor_arguments)
        if (argument) add_names(*argument, names);
}
inline void add_body_names(const std::vector<Statement>& body, Names& names);
inline void add_names(const Statement& s, Names& names) {
    names.insert(s.receiver);
    if (s.branch_local) add_names(*s.branch_local, names);
    for (const auto* child : {&s.expression, &s.loop_step, &s.array_commit_length, &s.condition,
                              &s.condition_lhs, &s.condition_rhs})
        if (*child) add_names(**child, names);
    for (const auto& value : s.array_commit_values)
        if (value) add_names(*value, names);
    add_body_names(s.then_statements, names);
    add_body_names(s.else_statements, names);
}

/** The local a statement declares for the rest of its body, or null. */
inline const LocalBinding* declared(const Statement& s) {
    return s.kind == Statement::Kind::ScopedLocal ? s.branch_local.get() : nullptr;
}

/** Names a body uses but does not declare itself. */
inline void add_body_names(const std::vector<Statement>& body, Names& names) {
    Names used;
    for (auto s = body.rbegin(); s != body.rend(); ++s) {
        if (const auto* local = declared(*s)) used.erase(local->name);
        add_names(*s, used);
    }
    names.insert(used.begin(), used.end());
}

/** Whether a later iteration can use the names of `s` again. */
inline bool repeats(const Statement& s) {
    return s.kind == Statement::Kind::Loop || s.kind == Statement::Kind::ForIndex ||
        s.kind == Statement::Kind::ForEach;
}

/** The names that can still be used where the jumps of a loop body lead. */
struct JumpNames {
    Names after_break;
    Names after_continue;
};

/** Adds the names that the jumps in `s` still need, but not those of its own loops. */
inline void add_jump_names(const Statement& s, const JumpNames& jumps, Names& names) {
    if (s.kind == Statement::Kind::Break)
        names.insert(jumps.after_break.begin(), jumps.after_break.end());
    else if (s.kind == Statement::Kind::Continue)
        names.insert(jumps.after_continue.begin(), jumps.after_continue.end());
    else if (!repeats(s))
        for (const auto* body : {&s.then_statements, &s.else_statements})
            for (const auto& child : *body) add_jump_names(child, jumps, names);
}

/**
 * The names that can still be used before each statement of `body`, given
 * those after it. The last entry is `after`. `jumps` belongs to the loop
 * around `body`, if there is one.
 */
inline std::vector<Names> live_before(const std::vector<Statement>& body, const Names& after,
                                      const JumpNames* jumps = nullptr) {
    std::vector<Names> live(body.size() + 1);
    live[body.size()] = after;
    for (std::size_t i = body.size(); i-- > 0;) {
        // The next statement does not run after a return or a jump.
        if (body[i].kind != Statement::Kind::Return && body[i].kind != Statement::Kind::Break &&
                body[i].kind != Statement::Kind::Continue)
            live[i] = live[i + 1];
        if (jumps) add_jump_names(body[i], *jumps, live[i]);
        if (const auto* local = declared(body[i])) live[i].erase(local->name);
        add_names(body[i], live[i]);
    }
    return live;
}

/** The same for the locals of a function, which run before its statements. */
inline std::vector<Names> live_before(const std::vector<LocalBinding>& locals, const Names& after) {
    std::vector<Names> live(locals.size() + 1);
    live[locals.size()] = after;
    for (std::size_t i = locals.size(); i-- > 0;) {
        live[i] = live[i + 1];
        live[i].erase(locals[i].name);
        add_names(locals[i], live[i]);
    }
    return live;
}

/** Names used after the last statement: guards, the result and a caught throw. */
inline void add_tail_names(const Function& fn, Names& names) {
    for (const auto& guard : fn.early_returns)
        for (const auto* child : {&guard.condition, &guard.lhs, &guard.rhs, &guard.result})
            if (*child) add_names(**child, names);
    if (fn.result) add_names(*fn.result, names);
    if (fn.caught_throw_value) add_names(*fn.caught_throw_value, names);
    for (const auto& cleanup : fn.caught_throw_defers) add_names(cleanup, names);
}

inline bool has_defer(const std::vector<Statement>& body) {
    for (const auto& s : body)
        if (s.kind == Statement::Kind::Defer || has_defer(s.then_statements) || has_defer(s.else_statements))
            return true;
    return false;
}

/** Whether the body gives `name` away: takes it, or returns it as a class. */
inline bool gives_away(const Function& fn, const std::string& name) {
    bool found = false;
    auto seen = [&](const Expression& e) {
        found = found || (e.kind == Expression::Kind::Take && e.left &&
            e.left->kind == Expression::Kind::Variable && e.left->name == name);
    };
    auto returned = [&](const Expression* e, auto& self) -> void {
        if (!e || fn.return_class.empty()) return;
        if (e->kind == Expression::Kind::Conditional) {
            self(e->when_true.get(), self);
            self(e->when_false.get(), self);
        }
        found = found || (e->kind == Expression::Kind::Variable && e->name == name);
    };
    auto statements = [&](const std::vector<Statement>& body, auto& self) -> void {
        for (const auto& s : body) {
            visit(s, seen);
            if (s.branch_local && s.branch_local->move_source == name) found = true;
            if (s.kind == Statement::Kind::Return) returned(s.expression.get(), returned);
            self(s.then_statements, self);
            self(s.else_statements, self);
        }
    };
    for (const auto& local : fn.locals) {
        visit(local, seen);
        found = found || local.move_source == name;
    }
    statements(fn.statements, statements);
    for (const auto& guard : fn.early_returns) {
        for (const auto* child : {&guard.condition, &guard.lhs, &guard.rhs, &guard.result})
            if (*child) visit(**child, seen);
        returned(guard.result.get(), returned);
    }
    if (fn.result) visit(*fn.result, seen);
    returned(fn.result.get(), returned);
    return found;
}

} // namespace oreslang::ast_names
