#pragma once

#include "oreslang/frontend/Parser.hpp"
#include "oreslang/frontend/CallableSelector.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace oreslang {

struct RealtimeAnalysisReport {
    bool source_admitted = false;
    bool artifact_certified = false;
    std::string profile = "native-hard-rt";
    std::string entry;
    std::string diagnostic = "RT009_SCHEDULING_UNPROVEN";
    std::string reason = "analysis not run";
    FunctionEffects transitive_effects{};
    std::size_t reachable_functions = 0;
    std::size_t max_call_depth = 0;
    std::uint64_t bounded_loop_iterations = 0;
    bool bounded_cleanup = true;
    bool bounded_calls = true;

    static std::string json_escape(std::string_view value) {
        std::string out;
        out.reserve(value.size() + 8);
        for (const unsigned char ch : value) {
            switch (ch) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (ch < 0x20) {
                        static constexpr char hex[] = "0123456789abcdef";
                        out += "\\u00";
                        out += hex[(ch >> 4) & 0xf];
                        out += hex[ch & 0xf];
                    } else {
                        out += static_cast<char>(ch);
                    }
            }
        }
        return out;
    }

    std::string to_json() const {
        std::ostringstream out;
        out << "{\n"
            << "  \"schema_version\": 1,\n"
            << "  \"profile\": \"" << json_escape(profile) << "\",\n"
            << "  \"entry\": \"" << json_escape(entry) << "\",\n"
            << "  \"source_admitted\": " << (source_admitted ? "true" : "false") << ",\n"
            << "  \"artifact_certified\": false,\n"
            << "  \"certification_status\": \"compiler-admission-only\",\n"
            << "  \"diagnostic\": \"" << json_escape(diagnostic) << "\",\n"
            << "  \"reason\": \"" << json_escape(reason) << "\",\n"
            << "  \"effects_bits\": " << transitive_effects.bits << ",\n"
            << "  \"reachable_functions\": " << reachable_functions << ",\n"
            << "  \"max_call_depth\": " << max_call_depth << ",\n"
            << "  \"bounded_loop_iterations\": " << bounded_loop_iterations << ",\n"
            << "  \"bounded_calls\": " << (bounded_calls ? "true" : "false") << ",\n"
            << "  \"bounded_cleanup\": " << (bounded_cleanup ? "true" : "false") << ",\n"
            << "  \"full_guest_aot_proven\": false,\n"
            << "  \"linked_artifact_audit_required\": true\n"
            << "}\n";
        return out.str();
    }
};

namespace realtime_detail {

inline constexpr std::size_t kMaxRealtimeCallDepth = 64;
inline constexpr std::size_t kMaxRealtimeFunctions = 4096;
inline constexpr std::size_t kMaxRealtimeCallEdges = 16384;

inline std::string function_key(std::string_view name, std::size_t arity) {
    return std::string(name) + "/" + std::to_string(arity);
}

struct DirectFacts {
    FunctionEffects effects{};
    std::vector<std::string> calls;
    bool bounded_cleanup = true;
    bool bounded_calls = true;
    bool unsupported_runtime = false;
    // Explicit copy/share needs a verified scalar-vs-buffer and ownership/
    // refcount lowering proof. Do not presume these are free register moves.
    bool unqualified_copy_or_share = false;
    bool unmodeled_expression = false;
    bool call_budget_exceeded = false;
    std::size_t call_limit = 0;
    std::uint64_t loop_iterations = 0;
};

inline void add_effect(DirectFacts& facts, FunctionEffect effect) {
    facts.effects.bits |= static_cast<std::uint32_t>(effect);
}

// Narrow structural proof for a positive divisor, not general flow analysis.
// Both reads are the same scalar binding with no intervening effectful node.
// The ordinary type/ownership checker and recursive effect scan still run.
inline bool proven_positive_remainder_divisor(const Expression* expr) {
    using K = Expression::Kind;
    const auto scalar = [](const Expression* e, K kind) {
        return e && e->kind == kind && e->resolved_type == ScalarType::I64 &&
            e->resolved_class.empty() && e->sum_type.empty() &&
            !e->left && !e->right && !e->condition && !e->condition_lhs &&
            !e->condition_rhs && !e->when_true && !e->when_false &&
            e->arguments.empty() && e->argument_names.empty() &&
            e->type_arguments.empty() && !e->type_arguments_present &&
            !e->native_box_read;
    };
    if (!expr || expr->kind != K::Conditional ||
        expr->resolved_type != ScalarType::I64 ||
        !expr->resolved_class.empty() || !expr->sum_type.empty() ||
        expr->left || expr->right || expr->condition_lhs || expr->condition_rhs ||
        !expr->arguments.empty() || !expr->condition ||
        expr->condition->kind != K::Greater ||
        expr->condition->resolved_type != ScalarType::Bool)
        return false;
    const auto* condition = expr->condition.get();
    const auto* variable = condition->left.get();
    const auto* zero = condition->right.get();
    const auto* selected = expr->when_true.get();
    const auto* fallback = expr->when_false.get();
    return scalar(variable, K::Variable) && scalar(zero, K::Integer) &&
        zero->integer == 0 && scalar(selected, K::Variable) &&
        !variable->name.empty() && variable->name == selected->name &&
        scalar(fallback, K::Integer) && fallback->integer > 0;
}

inline void scan_expression(const Expression* expr, DirectFacts& facts) {
    if (!expr || facts.call_budget_exceeded) return;
    scan_expression(expr->left.get(), facts);
    if (facts.call_budget_exceeded) return;
    scan_expression(expr->right.get(), facts);
    if (facts.call_budget_exceeded) return;
    scan_expression(expr->condition.get(), facts);
    if (facts.call_budget_exceeded) return;
    // ConditionalExpr owns compatibility and branch child edges outside left/right:
    // the proven-bool equality pair plus both lazy value arms. Realtime
    // admission must inspect every edge; skipping an unselected-looking arm
    // would let calls/allocation/state effects evade static accounting.
    scan_expression(expr->condition_lhs.get(), facts);
    if (facts.call_budget_exceeded) return;
    scan_expression(expr->condition_rhs.get(), facts);
    if (facts.call_budget_exceeded) return;
    scan_expression(expr->when_true.get(), facts);
    if (facts.call_budget_exceeded) return;
    scan_expression(expr->when_false.get(), facts);
    if (facts.call_budget_exceeded) return;
    for (const auto& argument : expr->arguments) {
        scan_expression(argument.get(), facts);
        if (facts.call_budget_exceeded) return;
    }

    switch (expr->kind) {
        case Expression::Kind::SumConstruct:
            add_effect(facts, FunctionEffect::Alloc); facts.unsupported_runtime = true; break;
        case Expression::Kind::SumAccess:
            add_effect(facts, FunctionEffect::StateRead); facts.unsupported_runtime = true;
            if (expr->name == "unwrap" || expr->name == "expect") add_effect(facts, FunctionEffect::Panic);
            break;
        case Expression::Kind::String:
            add_effect(facts, FunctionEffect::Alloc);
            break;
        case Expression::Kind::Console:
            add_effect(facts, FunctionEffect::Io);
            break;
        case Expression::Kind::Call:
            if (facts.calls.size() >= facts.call_limit) {
                facts.call_budget_exceeded = true;
                break;
            }
            if (expr->type_arguments_present || !expr->type_arguments.empty())
                facts.bounded_calls = false;
            facts.calls.push_back(function_key(expr->name, expr->arguments.size()));
            break;
        case Expression::Kind::RecordConstruct:
            // Constructing a region-backed record allocates a slot.
            add_effect(facts, FunctionEffect::Alloc);
            break;
        case Expression::Kind::ArrayCall:
            // Native Array<int> operations are classified by whether they can
            // admit element storage. Indexed read, indexed write and the
            // capacity-preserving clear() never allocate; add() may grow and
            // reserve() may admit a replacement buffer, so both stay Alloc.
            // get_copy() constructs a region-backed Option record, and every
            // other or future method name fails closed as allocating.
            //
            // This is a per-expression classification only. Creating an owner
            // still adds Alloc via LocalBinding.int_array / ClassField.int_array
            // (the region and owner table are not yet stack-promoted), so no
            // program containing an array is admitted to the strict hard-RT
            // profile by this split alone. Reserve-then-push remains
            // allocation-visible until capacity state is proven (CS18/CS19).
            if (expr->name == "get") {
                add_effect(facts, FunctionEffect::StateRead);
            } else if (expr->name == "set" || expr->name == "clear") {
                add_effect(facts, FunctionEffect::StateWrite);
            } else {
                add_effect(facts, FunctionEffect::Alloc);
            }
            break;
        case Expression::Kind::Field:
            add_effect(facts, FunctionEffect::StateRead);
            break;
        case Expression::Kind::BorrowMut:
        case Expression::Kind::Take:
            add_effect(facts, FunctionEffect::StateWrite);
            break;
        case Expression::Kind::Integer:
        case Expression::Kind::Boolean:
        case Expression::Kind::Variable:
        case Expression::Kind::Negate:
        case Expression::Kind::LogicalNot:
        case Expression::Kind::Add:
            if (expr->resolved_type == ScalarType::String) add_effect(facts, FunctionEffect::Alloc);
            break;
        case Expression::Kind::BitXor:
            break;
        case Expression::Kind::Divide:
            // General dynamic division may terminate. No sealed/RT admission.
        case Expression::Kind::DivideQuantity:
        case Expression::Kind::CheckedI32:
        case Expression::Kind::CheckRefinement:
            add_effect(facts, FunctionEffect::Panic);
            break;
        case Expression::Kind::Modulo:
        case Expression::Kind::Remainder: {
            // Qualify only a proven literal divisor. Keep the analyzer's
            // -1 proof conservative until it shares the code generator's
            // MIN % -1 special-case witness.
            const auto* rhs = expr->right.get();
            const auto* lhs = expr->left.get();
            const bool safe_literal_divisor = rhs && rhs->kind == Expression::Kind::Integer &&
                rhs->integer != 0 &&
                (rhs->integer != -1 ||
                 (lhs && lhs->kind == Expression::Kind::Integer &&
                  lhs->integer != std::numeric_limits<std::int64_t>::min()));
            if (!safe_literal_divisor && !proven_positive_remainder_divisor(rhs))
                add_effect(facts, FunctionEffect::Panic);
            break;
        }
        case Expression::Kind::Subtract:
        case Expression::Kind::Multiply:
        case Expression::Kind::Equal:
        case Expression::Kind::NotEqual:
        case Expression::Kind::Less:
        case Expression::Kind::LessEqual:
        case Expression::Kind::Greater:
        case Expression::Kind::GreaterEqual:
        case Expression::Kind::LogicalAnd:
        case Expression::Kind::LogicalOr:
        case Expression::Kind::LogicalXor:
        case Expression::Kind::Conditional:
            // These scalar operators are not explicit ownership transfers.
            // Their operands and lazy conditional arms are scanned above.
            break;
        case Expression::Kind::Copy:
        case Expression::Kind::DeepCopy:
        case Expression::Kind::Share:
            // Until the typed MIR proves a register-only copy or a bounded
            // zero-allocation share, these operations cannot enter strict RT
            // just because a shallow AST expression has no Alloc effect.
            facts.unqualified_copy_or_share = true;
            break;
        case Expression::Kind::Borrow:
            break;
        default:
            // Newly introduced or corrupted AST kinds are not pure by default.
            // The strict profile must explicitly classify every expression.
            facts.unmodeled_expression = true;
            break;
    }
}

inline void scan_binding(const LocalBinding& binding, DirectFacts& facts) {
    if (facts.call_budget_exceeded) return;
    // Await metadata lives on LocalBinding even if the producer fields were
    // not populated. Reject this AST shape rather than assuming a pure local.
    if (!binding.task_await_name.empty() || !binding.future_await_name.empty())
        add_effect(facts, FunctionEffect::Suspend);
    scan_expression(binding.initializer.get(), facts);
    for (const auto& argument : binding.constructor_arguments) {
        scan_expression(argument.get(), facts);
        if (facts.call_budget_exceeded) return;
    }
    if (binding.heap_owned || binding.int_array || !binding.sum_type.empty())
        add_effect(facts, FunctionEffect::Alloc);
    // Materializing an immutable class view allocates a root descriptor even
    // when its initializer is only a named value, rather than a constructor.
    if (binding.record_view && !binding.class_name.empty()) {
        add_effect(facts, FunctionEffect::Alloc);
        facts.unsupported_runtime = true;
    }
}

// A stack-local nominal constructor can still execute field initializer
// expressions (and allocate implicit owned arrays/sum descriptors). They
// live on the ClassDecl, not on LocalBinding.initializer, so scanning only
// constructor call arguments would incorrectly certify an allocating path.
inline void scan_constructor_fields(
        const LocalBinding& binding, const Program& program, DirectFacts& facts) {
    const auto cls = std::find_if(program.classes.begin(), program.classes.end(),
        [&](const ClassDecl& candidate) { return candidate.name == binding.class_name; });
    if (cls == program.classes.end()) {
        facts.unsupported_runtime = true;
        return;
    }
    for (const ClassField& field : cls->fields) {
        // Constructors may allocate implicitly even without an initializer
        // expression: owned arrays, sum storage and nested nominal records
        // have no currently certified fixed-capacity hard-RT resource proof.
        if (field.int_array || !field.sum_type.empty() || !field.class_name.empty())
            add_effect(facts, FunctionEffect::Alloc);
        if (field.int_array) continue;
        if (!field.initializer_expression) {
            facts.unsupported_runtime = true;
            continue;
        }
        scan_expression(field.initializer_expression.get(), facts);
        if (facts.call_budget_exceeded) return;
    }
}

inline void scan_statement(const Statement& statement, DirectFacts& facts,
                           const Program* program = nullptr) {
    if (facts.call_budget_exceeded) return;
    scan_expression(statement.expression.get(), facts);
    scan_expression(statement.condition.get(), facts);
    scan_expression(statement.condition_lhs.get(), facts);
    scan_expression(statement.condition_rhs.get(), facts);
    scan_expression(statement.loop_step.get(), facts);
    scan_expression(statement.array_commit_length.get(), facts);
    for (const auto& value : statement.array_commit_values) {
        scan_expression(value.get(), facts);
        if (facts.call_budget_exceeded) return;
    }
    if (statement.branch_local) {
        scan_binding(*statement.branch_local, facts);
        if (facts.call_budget_exceeded) return;
        // Scoped/branch locals use the same nominal constructor metadata as
        // function locals. Without this pass, implicit field allocation and
        // transitive initializer calls evade strict hard-RT admission.
        if (statement.branch_local->new_class) {
            if (!program) facts.unsupported_runtime = true;
            else scan_constructor_fields(*statement.branch_local, *program, facts);
        }
    }
    if (facts.call_budget_exceeded) return;

    if (statement.kind == Statement::Kind::FieldWrite || statement.kind == Statement::Kind::ScalarWrite)
        add_effect(facts, FunctionEffect::StateWrite);
    if (statement.kind == Statement::Kind::ArrayCommitFilled)
        add_effect(facts, FunctionEffect::Alloc);
    if (statement.kind == Statement::Kind::Defer)
        facts.bounded_cleanup = false;
    if (statement.kind == Statement::Kind::ForEach || statement.kind == Statement::Kind::ForIndex) {
        add_effect(facts, FunctionEffect::StateRead);
        // Synchronous array iteration is not yet a certified scheduler/fuel
        // loop. Do not admit it into strict realtime or pretend it can yield.
        facts.unsupported_runtime = true;
    }

    for (const auto& nested : statement.then_statements) {
        scan_statement(nested, facts, program);
        if (facts.call_budget_exceeded) return;
    }
    for (const auto& nested : statement.else_statements) {
        scan_statement(nested, facts, program);
        if (facts.call_budget_exceeded) return;
    }
}

inline DirectFacts direct_facts(const Function& function, std::size_t call_limit,
                                const Program* program = nullptr) {
    DirectFacts facts;
    facts.call_limit = call_limit;
    // Async/task/pipeline and lifecycle-await syntax is represented in dedicated
    // Function fields, not in locals/statements/result. Without this gate, a
    // function containing only a constant result plus a scheduler operation
    // incorrectly appears effect-free to the hard-RT transitive checker.
    // Until bounded scheduler, continuation lifetime and allocation proofs are
    // part of verified MIR, all of these forms must reject as suspending.
    if (function.async_source_i64 ||
        !function.source_tasks.empty() ||
        !function.future_pipelines.empty() ||
        !function.ready_await_actor.empty() ||
        !function.done_await_actor.empty() ||
        function.ready_await_form != NativeAwaitForm::None ||
        !function.ready_future_name.empty() ||
        !function.ready_future_actor.empty()) {
        add_effect(facts, FunctionEffect::Suspend);
    }
    // Uninstantiated generic source declarations have no closed RT witness.
    if (!function.generic_parameters.empty()) facts.bounded_calls = false;
    // Even a passthrough validates a region-backed descriptor at entry. The
    // scalar ABI does not make sum storage a certified hard-RT resource.
    if (!function.return_sum.empty() || std::any_of(function.parameters.begin(), function.parameters.end(),
            [](const Parameter& p) { return !p.sum_type.empty(); }))
        facts.unsupported_runtime = true;
    // Returning a named leaf record snapshots fields into native region storage.
    if (!function.return_class.empty()) add_effect(facts, FunctionEffect::Alloc);

    for (const auto& local : function.locals) {
        scan_binding(local, facts);
        if (facts.call_budget_exceeded) return facts;
        if (local.new_class) {
            // A standalone direct-facts check without its class table cannot
            // certify constructor defaults; the whole-program check provides it.
            if (!program) facts.unsupported_runtime = true;
            else scan_constructor_fields(local, *program, facts);
            if (facts.call_budget_exceeded) return facts;
        }
    }
    for (const auto& statement : function.statements) {
        scan_statement(statement, facts, program);
        if (facts.call_budget_exceeded) return facts;
    }
    for (const auto& guard : function.early_returns) {
        scan_expression(guard.condition.get(), facts);
        scan_expression(guard.lhs.get(), facts);
        scan_expression(guard.rhs.get(), facts);
        scan_expression(guard.result.get(), facts);
        if (facts.call_budget_exceeded) return facts;
    }
    for (const auto& write : function.actor_field_writes) {
        add_effect(facts, FunctionEffect::StateWrite);
        scan_expression(write.expression.get(), facts);
        if (facts.call_budget_exceeded) return facts;
    }
    for (const auto& send : function.actor_sends) {
        scan_expression(send.payload.get(), facts);
        if (facts.call_budget_exceeded) return facts;
    }
    scan_expression(function.result.get(), facts);
    if (facts.call_budget_exceeded) return facts;
    scan_expression(function.caught_throw_value.get(), facts);
    if (facts.call_budget_exceeded) return facts;

    if (function.caught_throw_value)
        add_effect(facts, FunctionEffect::Throw);
    if (!function.caught_throw_defers.empty()) {
        facts.bounded_cleanup = false;
        for (const auto& statement : function.caught_throw_defers) {
            scan_statement(statement, facts, program);
            if (facts.call_budget_exceeded) return facts;
        }
    }

    if (!function.actor_spawns.empty()) {
        add_effect(facts, FunctionEffect::Alloc);
        facts.unsupported_runtime = true;
    }
    if (!function.actor_sends.empty() || !function.actor_stops.empty() ||
        !function.actor_actions.empty()) {
        // Mailbox admission and scheduler blocking bounds are not yet carried
        // in this AST, so fail closed for the strict profile.
        add_effect(facts, FunctionEffect::Block);
        facts.unsupported_runtime = true;
    }

    if (function.scalar_while) {
        const auto initial = function.scalar_while->initial;
        const auto upper = function.scalar_while->upper_bound;
        if (upper > initial)
            facts.loop_iterations =
                static_cast<std::uint64_t>(upper) -
                static_cast<std::uint64_t>(initial);
    }

    return facts;
}

inline bool disallowed_effects(FunctionEffects effects, std::string& diagnostic,
                               std::string& reason) {
    if (!effects.valid()) {
        diagnostic = "RT009_SCHEDULING_UNPROVEN";
        reason = "unknown function-effect bit";
        return true;
    }
    if (effects.has(FunctionEffect::Alloc)) {
        diagnostic = "RT001_UNBOUNDED_ALLOCATION";
        reason = "reachable source may allocate outside the fixed RT arena";
        return true;
    }
    if (effects.has(FunctionEffect::Block) ||
        effects.has(FunctionEffect::Io) ||
        effects.has(FunctionEffect::Suspend)) {
        diagnostic = "RT002_UNBOUNDED_BLOCKING";
        reason = "reachable source may block, suspend, or perform unqualified I/O";
        return true;
    }
    if (effects.has(FunctionEffect::Ffi)) {
        diagnostic = "RT007_UNKNOWN_FFI";
        reason = "reachable source permits unqualified FFI";
        return true;
    }
    if (effects.has(FunctionEffect::Throw) ||
        effects.has(FunctionEffect::Raise) ||
        effects.has(FunctionEffect::Panic)) {
        diagnostic = "RT006_UNBOUNDED_CLEANUP";
        reason = "reachable exceptional cleanup bound is not proven";
        return true;
    }
    return false;
}

} // namespace realtime_detail

inline RealtimeAnalysisReport analyze_native_hard_rt(
    const Program& program,
    std::string_view entry = "main/0") {

    RealtimeAnalysisReport report;
    report.entry = std::string(entry);

    if (!program.cooperative_loops.empty()) {
        report.diagnostic = "RT002_UNBOUNDED_BLOCKING";
        report.reason = "standalone cooperative continuation is not yet RT-scheduler qualified";
        return report;
    }
    if (!program.actors.empty()) {
        report.diagnostic = "RT009_SCHEDULING_UNPROVEN";
        report.reason = "source actors await fixed-capacity mailbox/scheduler proof";
        return report;
    }
    if (program.functions.size() > realtime_detail::kMaxRealtimeFunctions) {
        report.diagnostic = "RT003_WCET_UNPROVEN";
        report.reason = "hard-RT function count exceeds compiler qualification ceiling";
        return report;
    }

    std::unordered_map<std::string, const Function*> functions;
    for (const auto& function : program.functions) {
        const auto key =
            realtime_detail::function_key(function.name, function.parameters.size());
        if (!functions.emplace(key, &function).second) {
            report.diagnostic = "RT005_DYNAMIC_CODE";
            report.reason = "duplicate native callable identity";
            return report;
        }
    }

    if (!functions.count(report.entry)) {
        report.diagnostic = "RT005_DYNAMIC_CODE";
        report.reason = "hard-RT entry function is missing";
        return report;
    }

    std::unordered_map<std::string, realtime_detail::DirectFacts> direct;
    std::size_t call_edges = 0;
    for (const auto& [key, function] : functions) {
        const auto remaining_edges =
            realtime_detail::kMaxRealtimeCallEdges - call_edges;
        auto facts = realtime_detail::direct_facts(*function, remaining_edges, &program);
        if (facts.call_budget_exceeded) {
            report.diagnostic = "RT003_WCET_UNPROVEN";
            report.reason = "hard-RT call-edge count exceeds compiler qualification ceiling";
            return report;
        }
        call_edges += facts.calls.size();
        direct.emplace(key, std::move(facts));
    }

    std::unordered_map<std::string, FunctionEffects> closed_effects;
    std::unordered_map<std::string, std::size_t> closed_depth;
    std::unordered_map<std::string, std::uint64_t> closed_loops;
    std::unordered_set<std::string> active;
    std::unordered_set<std::string> reachable;
    bool bounded_cleanup = true;
    bool bounded_calls = true;
    bool unsupported_runtime = false;
    bool unqualified_copy_or_share = false;
    bool unmodeled_expression = false;
    std::string failure;
    std::string failure_diagnostic;

    std::function<FunctionEffects(const std::string&)> visit =
        [&](const std::string& key) -> FunctionEffects {
        const auto cached = closed_effects.find(key);
        if (cached != closed_effects.end()) return cached->second;
        if (active.size() >= realtime_detail::kMaxRealtimeCallDepth) {
            failure = "call depth exceeds hard-RT compiler qualification ceiling";
            failure_diagnostic = "RT003_WCET_UNPROVEN";
            return {};
        }
        if (!active.insert(key).second) {
            failure = "recursive call graph is not admitted";
            failure_diagnostic = "RT008_UNBOUNDED_LOOP";
            return {};
        }

        const auto found = functions.find(key);
        if (found == functions.end()) {
            failure = "unresolved or external call: " + key;
            failure_diagnostic = "RT005_DYNAMIC_CODE";
            active.erase(key);
            return {};
        }

        reachable.insert(key);
        const Function* function = found->second;
        auto facts = direct.at(key);
        FunctionEffects effects = facts.effects;
        std::size_t depth = 1;
        std::uint64_t loops = facts.loop_iterations;
        bounded_cleanup = bounded_cleanup && facts.bounded_cleanup;
        bounded_calls = bounded_calls && facts.bounded_calls;
        unsupported_runtime = unsupported_runtime || facts.unsupported_runtime;
        unqualified_copy_or_share =
            unqualified_copy_or_share || facts.unqualified_copy_or_share;
        unmodeled_expression = unmodeled_expression || facts.unmodeled_expression;

        for (const auto& child : facts.calls) {
            const FunctionEffects child_effects = visit(child);
            if (!failure.empty()) {
                active.erase(key);
                return {};
            }
            effects = effects.united(child_effects);
            const auto child_depth = closed_depth.at(child);
            depth = std::max(depth, child_depth + 1);
            const auto child_loops = closed_loops.at(child);
            if (child_loops > UINT64_MAX - loops) {
                failure = "bounded loop count overflow";
                failure_diagnostic = "RT008_UNBOUNDED_LOOP";
                active.erase(key);
                return {};
            }
            loops += child_loops;
        }

        if (function->has_declared_effects) {
            if (!function->declared_effects.valid() ||
                !function->declared_effects.permits(effects)) {
                failure = "declared using-effects do not cover transitive inferred effects for " + key;
                failure_diagnostic = "RT009_SCHEDULING_UNPROVEN";
                active.erase(key);
                return {};
            }
            std::string diagnostic;
            std::string reason;
            if (realtime_detail::disallowed_effects(
                    function->declared_effects, diagnostic, reason)) {
                failure = "hard-RT entry reaches function declaring disallowed capability: " + key;
                failure_diagnostic = diagnostic;
                active.erase(key);
                return {};
            }
        }

        active.erase(key);
        closed_depth.emplace(key, depth);
        closed_loops.emplace(key, loops);
        closed_effects.emplace(key, effects);
        return effects;
    };

    report.transitive_effects = visit(report.entry);
    report.reachable_functions = reachable.size();
    report.bounded_cleanup = bounded_cleanup;
    report.bounded_calls = bounded_calls;

    if (!failure.empty()) {
        report.diagnostic = failure_diagnostic.empty()
            ? "RT009_SCHEDULING_UNPROVEN"
            : failure_diagnostic;
        report.reason = failure;
        return report;
    }

    report.max_call_depth = closed_depth.at(report.entry);
    report.bounded_loop_iterations = closed_loops.at(report.entry);

    if (!report.bounded_calls) {
        report.diagnostic = "RT005_DYNAMIC_CODE";
        report.reason = "generic/dynamic call qualification is not proven";
        return report;
    }
    if (!report.bounded_cleanup) {
        report.diagnostic = "RT006_UNBOUNDED_CLEANUP";
        report.reason = "defer/exception cleanup bound is not proven";
        return report;
    }
    if (unmodeled_expression) {
        report.diagnostic = "RT015_UNMODELED_EXPRESSION";
        report.reason = "reachable AST expression kind lacks strict RT effect classification";
        return report;
    }
    if (unqualified_copy_or_share) {
        report.diagnostic = "RT014_ZERO_COPY_UNPROVEN";
        report.reason = "reachable explicit copy/share lacks verified bounded, allocation-free native lowering";
        return report;
    }
    if (unsupported_runtime) {
        report.diagnostic = "RT009_SCHEDULING_UNPROVEN";
        report.reason = "actor runtime scheduling/mailbox bounds are not proven";
        return report;
    }

    if (realtime_detail::disallowed_effects(
            report.transitive_effects, report.diagnostic, report.reason)) {
        return report;
    }

    report.source_admitted = true;
    report.diagnostic = "OK";
    report.reason =
        "source call graph is bounded and contains no currently disallowed hard-RT effects";
    return report;
}

} // namespace oreslang
