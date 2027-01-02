#pragma once
#include "oreslang/frontend/Parser.hpp"
#include "oreslang/types/ScalarOnlyShape.hpp"
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <utility>
namespace oreslang {
// Strict, source-AST admission. This is an experimental BPF IR subset only,
// NOT a certificate of Linux kernel verifier acceptance.
struct EbpfXdpAdmission final {
  static void require(const Program& source) {
    if (!source.module.empty() || !source.classes.empty() || !source.actors.empty() ||
        !source.cooperative_loops.empty() || source.functions.size() != 1)
      throw std::runtime_error("eBPF XDP requires one pure scalar function and no modules/actors/classes");
    require_scalar_only_shape(source, "eBPF XDP");
    const auto& fn = source.functions.front();
    if (fn.name != "xdp_action" || !fn.exported || fn.returns_void || !fn.result ||
        fn.parameters.size() != 1 || fn.parameters.front().name != "packet_nonempty" ||
        fn.parameters.front().mode != Parameter::Mode::Value ||
        !fn.parameters.front().class_name.empty() ||
        !fn.parameters.front().generic_type.empty() ||
        !fn.generic_parameters.empty() || fn.scalar_while ||
        !fn.locals.empty() || !fn.statements.empty() || fn.early_returns.size() > 8 ||
        !fn.actor_spawns.empty() || !fn.actor_sends.empty() ||
        !fn.actor_stops.empty() || !fn.actor_actions.empty() ||
        !fn.actor_field_writes.empty() || fn.caught_throw_value ||
        !fn.caught_throw_defers.empty() || fn.has_declared_effects)
      throw std::runtime_error("eBPF XDP requires pub fnc xdp_action(int packet_nonempty): int, scalar return and equality guards only");
    std::size_t nodes = 0;
    check_expr(*fn.result, 0, nodes);
    for (const auto& guard : fn.early_returns) {
      const auto [lhs, rhs] = equality_sides(guard);
      if (!guard.result) throw std::runtime_error("eBPF XDP malformed guard rejected");
      check_expr(*lhs, 0, nodes);
      check_expr(*rhs, 0, nodes);
      check_expr(*guard.result, 0, nodes);
    }
    // The sole guest parameter is a checked 0/1 predicate. Enumerate the
    // complete input domain and prove that ALL reachable outcomes are actions
    // actually supported by this prototype. Do NOT permit XDP_REDIRECT (4)
    // without setting redirect metadata through an approved helper/map, nor
    // XDP_TX (3) before a packet/device ownership policy is established.
    for (std::int64_t input : {std::int64_t{0}, std::int64_t{1}}) {
      const auto action = evaluate_function(fn, input);
      if (action != 1 && action != 2)
        throw std::runtime_error(
            "eBPF XDP policy outcome must be XDP_DROP(1) or XDP_PASS(2)");
    }
  }
  // The two operands of an equality guard that returns when it holds. An
  // else-free `guard` returns when its condition is FALSE; refuse it here
  // rather than emit the policy inverted.
  static std::pair<const Expression*, const Expression*> equality_sides(const GuardedReturn& guard) {
    const Expression* lhs = guard.lhs.get();
    const Expression* rhs = guard.rhs.get();
    if (guard.condition) {
      if (lhs || rhs || guard.condition->kind != Expression::Kind::Equal)
        throw std::runtime_error("eBPF XDP requires equality guards");
      lhs = guard.condition->left.get();
      rhs = guard.condition->right.get();
    }
    if (guard.return_on_false || !lhs || !rhs)
      throw std::runtime_error("eBPF XDP requires equality guards that return when true");
    return {lhs, rhs};
  }

private:
  // Source int arithmetic never wraps: ordinary native code traps instead.
  // A packet program cannot trap, so any reachable overflow is refused here.
  // That also makes the emitter's unflagged i64 arithmetic exact.
  static std::int64_t evaluate_expr(const Expression& e, std::int64_t bit) {
    using Kind = Expression::Kind;
    std::int64_t out = 0;
    bool overflow = false;
    switch (e.kind) {
      case Kind::Integer: return e.integer;
      case Kind::Variable: return bit;
      case Kind::Negate:
        overflow = __builtin_sub_overflow(std::int64_t{0}, evaluate_expr(*e.left, bit), &out); break;
      case Kind::Add:
        overflow = __builtin_add_overflow(evaluate_expr(*e.left, bit), evaluate_expr(*e.right, bit), &out); break;
      case Kind::Subtract:
        overflow = __builtin_sub_overflow(evaluate_expr(*e.left, bit), evaluate_expr(*e.right, bit), &out); break;
      case Kind::Multiply:
        overflow = __builtin_mul_overflow(evaluate_expr(*e.left, bit), evaluate_expr(*e.right, bit), &out); break;
      default: throw std::runtime_error("eBPF XDP unadmitted effect in action proof");
    }
    if (overflow) throw std::runtime_error("eBPF XDP policy arithmetic can overflow int");
    return out;
  }
  static std::int64_t evaluate_function(const Function& fn, std::int64_t bit) {
    for (const auto& guard : fn.early_returns) {
      const auto [lhs, rhs] = equality_sides(guard);
      if (evaluate_expr(*lhs, bit) == evaluate_expr(*rhs, bit))
        return evaluate_expr(*guard.result, bit);
    }
    return evaluate_expr(*fn.result, bit);
  }
  static void check_expr(const Expression& e, std::size_t depth, std::size_t& nodes) {
    if (depth > 16 || ++nodes > 128)
      throw std::runtime_error("eBPF XDP scalar expression budget exceeded");
    if (!e.arguments.empty() || !e.argument_names.empty() ||
        !e.type_arguments.empty() || e.type_arguments_present)
      throw std::runtime_error("eBPF XDP rejects calls/type-argument syntax");
    using Kind = Expression::Kind;
    switch (e.kind) {
      case Kind::Integer:
        if (e.left || e.right || !e.name.empty())
          throw std::runtime_error("eBPF XDP malformed integer node");
        return;
      case Kind::Variable:
        if (e.left || e.right || e.name != "packet_nonempty")
          throw std::runtime_error("eBPF XDP only permits packet_nonempty variable");
        return;
      case Kind::Negate:
        if (!e.left || e.right) break;
        check_expr(*e.left, depth + 1, nodes); return;
      case Kind::Add: case Kind::Subtract: case Kind::Multiply:
        if (!e.left || !e.right) break;
        check_expr(*e.left, depth + 1, nodes);
        check_expr(*e.right, depth + 1, nodes); return;
      default:
        throw std::runtime_error("eBPF XDP rejects heap, field, call, move, borrow and unsupported expression effects");
    }
    throw std::runtime_error("eBPF XDP malformed arithmetic expression");
  }
};
} // namespace oreslang
