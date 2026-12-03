#pragma once
#include <utility>

namespace oreslang {
// Only a non-escaping bool query of a statically checked Option<int> variable.
// The original Option is still checked/read by ordinary native SumAccess.
// No Result record or Error identity is materialized, and no ABI ID is assigned.
template <class Expr, class Sum>
bool fuse_native_option_trap_query(Expr& query, const Sum& source) {
    using K = typename Expr::Kind;
    using Scalar = decltype(source.value_type);
    if (source.kind != Sum::Kind::Option || source.name != "Option<int>" ||
            source.value_type != Scalar::I64 || source.error_type != Scalar::I64 || source.trap_error)
        return false;
    const auto no_extra_children = [](const Expr& e) {
        return !e.right && !e.condition && !e.condition_lhs && !e.condition_rhs &&
               !e.when_true && !e.when_false && !e.type_arguments_present &&
               e.type_arguments.empty() && e.argument_names.empty() &&
               !e.native_box_read && !e.pipeline_stage && e.resolved_class.empty() && e.sum_type.empty();
    };
    if ((query.kind != K::ArrayCall && query.kind != K::SumAccess) ||
            (query.name != "is_ok" && query.name != "is_err") || query.trap_origin ||
            !query.left || !query.arguments.empty() || !no_extra_children(query))
        return false;
    const auto& trap = *query.left;
    if (trap.kind != K::SumConstruct || !trap.trap_origin || trap.name != "Ok" ||
            trap.left || trap.arguments.size() != 1 || !trap.arguments.front() || !no_extra_children(trap))
        return false;
    const auto& operand = *trap.arguments.front();
    if (operand.kind != K::Variable || operand.name.empty() || operand.trap_origin ||
            operand.left || !operand.arguments.empty() || !no_extra_children(operand))
        return false;
    // Move the child into a separate owner before destroying its parent.
    auto preserved = std::move(query.left->arguments.front());
    query.name = query.name == "is_ok" ? "is_some" : "is_none";
    query.left = std::move(preserved);
    return true;
}
} // namespace oreslang
