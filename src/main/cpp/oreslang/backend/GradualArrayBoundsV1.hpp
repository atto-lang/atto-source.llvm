#pragma once

#include "oreslang/frontend/AttoIndexDeclarationsV1.hpp"

#include <limits>
#include <map>
#include <string_view>
#include <vector>

namespace oreslang::gradual_array_bounds_v1 {

struct Range {
    std::int64_t lo = std::numeric_limits<std::int64_t>::min();
    std::int64_t hi = std::numeric_limits<std::int64_t>::max();
};

struct Site {
    std::size_t offset;
    Range index;
    std::int64_t length;
    bool proved() const { return index.lo >= 0 && index.hi < length; }
};

struct State {
    std::map<std::string, Range> scalars;
    std::map<std::string, std::int64_t> array_lengths;
};

inline void need(bool accepted, const char* reason) {
    if (!accepted) throw std::runtime_error(std::string("E_VERIFY_BOUNDS_UNSUPPORTED: ") + reason);
}

// Admission uses the compiler's resolved, checked native AST. Only exact
// lexical owners and explicit modeled operations are supported. Neither
// this pass nor its report is an input to native code generation.
class Analysis {
    using E = Expression::Kind;
    using S = Statement::Kind;
    unsigned work = 0;
    std::vector<Site> sites;

    void tick(unsigned depth) {
        need(++work <= 4096 && depth <= 32, "bounds analysis budget");
    }

    static Range arithmetic(E op, Range left, Range right) {
        Range result;
        if (op == E::Add) {
            if (__builtin_add_overflow(left.lo, right.lo, &result.lo) ||
                __builtin_add_overflow(left.hi, right.hi, &result.hi)) return {};
        } else if (__builtin_sub_overflow(left.lo, right.hi, &result.lo) ||
                   __builtin_sub_overflow(left.hi, right.lo, &result.hi)) {
            return {};
        }
        return result;
    }

    Range expression(const Expression& expr, State& state, unsigned depth, bool call_statement = false) {
        tick(depth);
        switch (expr.kind) {
            case E::Integer:
                return {expr.integer, expr.integer};
            case E::Variable: {
                const auto value = state.scalars.find(expr.name);
                need(value != state.scalars.end() && !expr.native_box_read, "scalar variable identity");
                return value->second;
            }
            case E::Add:
            case E::Subtract: {
                need(expr.left && expr.right, "arithmetic operands");
                const auto left = expression(*expr.left, state, depth + 1);
                const auto right = expression(*expr.right, state, depth + 1);
                return arithmetic(expr.kind, left, right);
            }
            case E::Negate:
                need(expr.left != nullptr, "negation operand");
                return arithmetic(E::Subtract, {0, 0}, expression(*expr.left, state, depth + 1));
            case E::Field:
            case E::ArrayCall: {
                need(expr.left && expr.left->kind == E::Variable, "lexical array owner required");
                auto owner = state.array_lengths.find(expr.left->name);
                need(owner != state.array_lengths.end(), "array owner identity");
                if (expr.kind == E::Field) {
                    need(expr.name == "size", "array field");
                    return {owner->second, owner->second};
                }
                const bool write = expr.name == "set";
                need(expr.arguments.size() == (write ? 2u : 1u) && expr.arguments.front(),
                    "array operation arity");
                const auto argument = expression(*expr.arguments.front(), state, depth + 1);
                if (write) {
                    need(call_statement && expr.arguments[1], "set requires a checked value");
                    (void)expression(*expr.arguments[1], state, depth + 1);
                }
                if (expr.name == "get" || write) {
                    sites.push_back({expr.offset, argument, owner->second});
                } else {
                    need(call_statement && expr.name == "add" && owner->second < 65536,
                        "array operation outside the checked get/set/add profile");
                    // This is the normal continuation of the checked ABI call.
                    ++owner->second;
                }
                return {};
            }
            default:
                need(false, "expression outside the closed array profile");
                return {};
        }
    }

    void local(const LocalBinding& local, State& state, unsigned depth) {
        tick(depth);
        need(!state.scalars.count(local.name) && !state.array_lengths.count(local.name),
            "shadowed binding");
        need(local.class_name.empty() && local.sum_type.empty() &&
            local.array_record_class.empty() && !local.native_box_i64 &&
            local.task_await_name.empty() && local.future_await_name.empty(),
            "binding outside the scalar/array profile");
        if (local.int_array) {
            need(local.array_element_type == ScalarType::I64 && !local.initializer &&
                local.constructor_arguments.empty() && !local.move_class,
                "array must be a freshly constructed lexical Array<int>");
            state.array_lengths.emplace(local.name, 0);
        } else {
            need(local.initializer && !local.assignable && !local.heap_owned &&
                local.scalar_type == ScalarType::I64, "immutable i64 local required");
            state.scalars.emplace(local.name, expression(*local.initializer, state, depth + 1));
        }
    }

    void condition(const Expression& cond, State& yes, State& no) {
        need(cond.left && cond.right && cond.left->kind == E::Variable &&
            cond.right->kind == E::Integer, "expected scalar comparison with a literal");
        auto left = yes.scalars.find(cond.left->name);
        need(left != yes.scalars.end(), "guard must name a scalar local");
        const auto value = cond.right->integer;
        Range taken = left->second;
        Range other = taken;
        switch (cond.kind) {
            case E::Equal:
                taken = {std::max(taken.lo, value), std::min(taken.hi, value)};
                break;
            case E::Greater:
            case E::LessEqual:
                need(value != std::numeric_limits<std::int64_t>::max(), "extreme guard");
                other.lo = std::max(other.lo, value + 1);
                taken.hi = std::min(taken.hi, value);
                if (cond.kind == E::Greater) std::swap(taken, other);
                break;
            case E::Less:
            case E::GreaterEqual:
                need(value != std::numeric_limits<std::int64_t>::min(), "extreme guard");
                other.lo = std::max(other.lo, value);
                taken.hi = std::min(taken.hi, value - 1);
                if (cond.kind == E::GreaterEqual) std::swap(taken, other);
                break;
            default:
                need(false, "comparison outside the bounds profile");
        }
        need(taken.lo <= taken.hi && other.lo <= other.hi, "unreachable guard arm");
        left->second = taken;
        no.scalars.at(cond.left->name) = other;
    }

    static bool names_counter(const std::unique_ptr<Expression>& expr, const std::string& name) {
        return expr && expr->kind == E::Variable && expr->name == name && !expr->native_box_read;
    }

    void counted_loop(const Statement& loop, const State& incoming, unsigned depth) {
        const auto* counter = loop.branch_local.get();
        need(counter && counter->initializer && counter->initializer->kind == E::Integer &&
            counter->initializer->integer == 0, "counted bounds loop must initialize its counter to zero");
        const auto& name = counter->name;
        need(!incoming.scalars.count(name) && !incoming.array_lengths.count(name),
            "counted loop counter shadows a tracked binding");
        const auto* guard = loop.condition.get();
        need(guard && guard->kind == E::Less && names_counter(guard->left, name) && guard->right,
            "counted bounds loop requires a strict upper guard on its counter");
        const auto* step = loop.loop_step.get();
        need(step && step->kind == E::Add && names_counter(step->left, name) && step->right &&
            step->right->kind == E::Integer && step->right->integer == 1,
            "counted bounds loop requires a unit increment of the same counter");

        State body = incoming;
        const auto& limit = *guard->right;
        need(limit.kind == E::Integer || limit.kind == E::Variable || limit.kind == E::Field,
            "counted bounds loop requires a stable scalar or array length bound");
        const auto upper = expression(limit, body, depth + 1);
        if (upper.hi <= 0) return; // The zero initializer cannot enter this loop.

        // Starting at zero and incrementing by one establishes a nonnegative
        // counter. A taken edge satisfies counter < limit <= upper.hi, so the
        // increment remains representable even when upper.hi is INT64_MAX.
        // The body admits no scalar rebindings or length changes.
        body.scalars.emplace(name, Range{0, upper.hi - 1});
        need(!statements(loop.then_statements, body, depth + 1, true),
            "counted bounds loop requires normal backedge control");
    }

    bool statements(const std::vector<Statement>& body, State& state, unsigned depth,
                    bool fixed_lengths = false) {
        for (const auto& stmt : body) {
            tick(depth);
            switch (stmt.kind) {
                case S::ScopedLocal:
                    need(stmt.branch_local != nullptr, "missing ordered local");
                    local(*stmt.branch_local, state, depth + 1);
                    break;
                case S::Call:
                    need(stmt.expression && stmt.expression->kind == E::ArrayCall,
                        "only checked array calls are supported inside the selected callable");
                    need(!fixed_lengths || stmt.expression->name != "add",
                        "counted bounds loop cannot change receiver length");
                    (void)expression(*stmt.expression, state, depth + 1, true);
                    break;
                case S::ForIndex:
                    counted_loop(stmt, state, depth);
                    break;
                case S::Return:
                    need(stmt.expression && &stmt == &body.back(), "terminal integer return required");
                    (void)expression(*stmt.expression, state, depth + 1);
                    return true;
                case S::Conditional: {
                    need(stmt.condition != nullptr, "missing checked branch condition");
                    State yes = state;
                    State no = state;
                    condition(*stmt.condition, yes, no);
                    const bool yes_returns = statements(stmt.then_statements, yes, depth + 1, fixed_lengths);
                    const bool no_returns = statements(stmt.else_statements, no, depth + 1, fixed_lengths);
                    need(yes_returns || no_returns, "a join of two continuing branches is unsupported");
                    if (yes_returns && no_returns) {
                        need(&stmt == &body.back(), "statement after terminal branch");
                        return true;
                    }
                    const auto& continuing = yes_returns ? no : yes;
                    // Only bindings from the outer lexical scope survive.
                    for (auto& [name, range] : state.scalars) range = continuing.scalars.at(name);
                    for (auto& [name, length] : state.array_lengths) length = continuing.array_lengths.at(name);
                    break;
                }
                default:
                    need(false, "statement outside the closed array profile");
            }
        }
        return false;
    }

public:
    std::vector<Site> run(const Function& fn) {
        need(!fn.returns_void && fn.return_type == ScalarType::I64 &&
            !fn.has_declared_effects && fn.early_returns.empty() &&
            !fn.caught_throw_value && fn.caught_throw_defers.empty(),
            "selected callable must have ordinary scalar control flow");
        State state;
        for (const auto& parameter : fn.parameters) {
            need(parameter.mode == Parameter::Mode::Value &&
                parameter.scalar_type == ScalarType::I64 &&
                parameter.class_name.empty() && parameter.sum_type.empty(),
                "selected callable requires scalar i64 parameters");
            state.scalars.emplace(parameter.name, Range{});
        }
        for (const auto& binding : fn.locals) {
            // Native desugaring captures discarded array-call statements in
            // compiler-owned temporaries. Their normal effects remain ordered.
            if (binding.initializer && binding.name.compare(0, 7, "$effect") == 0) {
                (void)expression(*binding.initializer, state, 0, true);
            } else {
                local(binding, state, 0);
            }
        }
        const bool returned = statements(fn.statements, state, 0);
        if (!returned) {
            need(fn.result != nullptr, "missing scalar return");
            (void)expression(*fn.result, state, 0);
        }
        return std::move(sites);
    }
};

inline std::string verify(const Program& program, std::string_view source,
                          std::string_view selected, bool require) {
    (void)index_facts_v1::declarations(program, source, "bounds.atto", true);
    const Function* fn = nullptr;
    for (const auto& candidate : program.functions) {
        if (candidate.name != selected) continue;
        if (fn) throw std::runtime_error("E_VERIFY_BOUNDS_SCOPE: ambiguous callable");
        fn = &candidate;
    }
    if (!fn) throw std::runtime_error("E_VERIFY_BOUNDS_SCOPE: unknown callable");
    const auto sites = Analysis().run(*fn);
    if (require && sites.empty())
        throw std::runtime_error("E_VERIFY_BOUNDS_EMPTY: selected callable has no bounds obligations");

    const auto sha = package_interface::sha256(std::vector<std::uint8_t>(source.begin(), source.end()));
    std::string report = "{\"schema\":\"atto-gradual-bounds-v1\",\"producer\":\"atto-source.llvm\",\"callable\":" +
        index_facts_v1::json_ascii(selected) + ",\"source_sha256\":" + index_facts_v1::json_ascii(sha) +
        ",\"obligations\":[";
    bool first = true;
    for (const auto& site : sites) {
        need(site.offset <= source.size(), "bounds source offset");
        const auto prefix = source.substr(0, site.offset);
        const auto line = std::count(prefix.begin(), prefix.end(), '\n') + 1;
        const auto newline = prefix.find_last_of('\n');
        const auto column = newline == std::string_view::npos ? prefix.size() + 1 : prefix.size() - newline;
        if (require && !site.proved()) {
            throw std::runtime_error("E_VERIFY_BOUNDS_UNPROVEN: line " + std::to_string(line) +
                " index interval " + std::to_string(site.index.lo) + "..=" +
                std::to_string(site.index.hi) + " is outside the proven bounds for length " +
                std::to_string(site.length));
        }
        if (!first) report += ',';
        first = false;
        report += "{\"line\":" + std::to_string(line) + ",\"column\":" + std::to_string(column) +
            ",\"index_min\":\"" + std::to_string(site.index.lo) +
            "\",\"index_max\":\"" + std::to_string(site.index.hi) +
            "\",\"length\":" + std::to_string(site.length) +
            ",\"result\":\"" + (site.proved() ? "proved" : "unresolved") +
            "\",\"runtime_check\":\"retained\"}";
    }
    return report + "]}";
}

} // namespace oreslang::gradual_array_bounds_v1
