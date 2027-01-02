#pragma once

#include "oreslang/frontend/Parser.hpp"

#include <cstddef>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Compiler-only native ownership metadata. No source-level pointer syntax,
// runtime borrowing or allocation authority is introduced by this header.
// A CFG join is safe only if every static place/capability classification
// agrees at all incoming predecessors. A move may differ between them only for
// a value whose release does nothing; it then counts as moved after the join.
namespace oreslang::native_ownership {

using Mode = Parameter::Mode;

struct LocalOwnership {
    Mode mode = Mode::Value;
    bool incoming_borrow = false; // exact caller-held formal, not a local view
    bool moved = false;
    bool heap_owned = false; // Experimental region slots cannot transfer ownership yet.
    bool native_box_i64 = false; // non-Copy Box<int> with compiler-validated .get
    bool int_array = false; // Non-copy lexical array; no borrows or escapes.
    bool nominal_sum_owner = false; // affine success-payload resource, even when absent
    bool record_view = false; // readonly materialized value, not an incoming loan
    bool mutable_owner = false; // lexical let mut or exclusive borrowed parameter
    bool assignable = false; // lexical slot replacement, not referent mutation
    std::size_t shared_loans = 0;
    bool exclusive_loan = false;
    // A subset of the aggregate loan counts identifies direct scalar slots
    // in a uniquely owned flat class. All other loans remain root-wide.
    std::unordered_map<std::string, std::size_t> direct_shared_loans;
    std::unordered_set<std::string> direct_exclusive_loans;
    // A count alone cannot detect replay of one loan while another stays live.
    // Ticket identity is compiler-local and never reaches generated code; zero
    // is never issued. Disjoint fields may hold several exclusive loans.
    std::size_t next_loan_ticket = 1;
    std::unordered_set<std::size_t> live_shared_tickets;
    std::unordered_set<std::size_t> live_exclusive_tickets;
    std::string class_name;
    std::string element_loan_root; // lexical array projection freezes this owner
    std::size_t element_loan_ticket = 0; // that loan's ticket in its owner
    std::string class_loan_root;   // named class loan; empty once the loan has ended
    std::size_t class_loan_ticket = 0; // that loan's ticket in its owner
    std::unordered_set<std::string> mutable_paths;
    std::unordered_map<std::string, std::string> subobjects;
    std::unordered_set<std::string> class_fields;
    std::unordered_set<std::string> class_array_fields;
    std::unordered_set<std::string> final_fields;
    std::unordered_set<std::string> public_fields;
    // Primitive i64 class fields can be moved and later restored by a write.
    std::unordered_set<std::string> moved_fields;
};
using Locals = std::unordered_map<std::string, LocalOwnership>;

inline bool same_affine_state(const Locals& left, const Locals& right);

/** A stack value whose release does nothing, so no path needs a drop flag. */
inline bool releases_nothing(const LocalOwnership& owner) {
    return !owner.heap_owned && !owner.native_box_i64 && !owner.int_array &&
        !owner.nominal_sum_owner && owner.class_array_fields.empty();
}

/**
 * Join two control-flow predecessors into `left`. A value moved on either path
 * is moved after the join, so a later use is rejected as a use after move.
 * False when the paths differ in any other way (loans, or an owner that has to
 * be released on only one of them).
 */
inline bool join_affine_state(Locals& left, Locals right) {
    for (auto& item : left) {
        const auto found = right.find(item.first);
        if (found == right.end()) return false;
        LocalOwnership& a = item.second;
        LocalOwnership& b = found->second;
        if (!releases_nothing(a) || !releases_nothing(b)) continue;
        a.moved = b.moved = a.moved || b.moved;
        a.moved_fields.insert(b.moved_fields.begin(), b.moved_fields.end());
        b.moved_fields = a.moved_fields;
    }
    return same_affine_state(left, right);
}

/** Names an owner of `before` that `after` moved, for a diagnostic. */
inline std::string moved_since(const Locals& before, const Locals& after) {
    std::string first; // deterministic: the hash map has no useful order
    for (const auto& item : before) {
        const auto now = after.find(item.first);
        if (now == after.end() || item.second.moved) continue;
        const bool field = now->second.moved_fields != item.second.moved_fields;
        if ((now->second.moved || field) && (first.empty() || item.first < first)) first = item.first;
    }
    return first.empty() ? first : ": '" + first + "' was moved in the loop body";
}

/** Whether control can reach the statement after this one. Loops count as reachable. */
inline bool falls_through(const Statement& statement);
inline bool falls_through(const std::vector<Statement>& body) {
    for (const auto& statement : body)
        if (!falls_through(statement)) return false;
    return true;
}
inline bool falls_through(const Statement& statement) {
    switch (statement.kind) {
        case Statement::Kind::Return:
        case Statement::Kind::Break:
        case Statement::Kind::Continue:
            return false;
        case Statement::Kind::Conditional:
            return falls_through(statement.then_statements) || falls_through(statement.else_statements);
        case Statement::Kind::UsingTelemetrySpan:
            return falls_through(statement.then_statements);
        default:
            return true;
    }
}

inline bool same_affine_state(const Locals& left, const Locals& right) {
    if (left.size() != right.size()) return false;
    for (const auto& item : left) {
        const auto found = right.find(item.first);
        if (found == right.end()) return false;
        const LocalOwnership& a = item.second;
        const LocalOwnership& b = found->second;
        if (
            a.mode != b.mode ||
            a.incoming_borrow != b.incoming_borrow ||
            a.moved != b.moved ||
            a.heap_owned != b.heap_owned ||
            a.native_box_i64 != b.native_box_i64 ||
            a.int_array != b.int_array ||
            a.nominal_sum_owner != b.nominal_sum_owner ||
            a.record_view != b.record_view ||
            a.mutable_owner != b.mutable_owner ||
            a.assignable != b.assignable ||
            a.shared_loans != b.shared_loans ||
            a.exclusive_loan != b.exclusive_loan ||
            a.direct_shared_loans != b.direct_shared_loans ||
            a.direct_exclusive_loans != b.direct_exclusive_loans ||
            a.live_shared_tickets != b.live_shared_tickets ||
            a.live_exclusive_tickets != b.live_exclusive_tickets ||
            a.class_name != b.class_name ||
            a.element_loan_root != b.element_loan_root ||
            a.element_loan_ticket != b.element_loan_ticket ||
            a.class_loan_root != b.class_loan_root ||
            a.class_loan_ticket != b.class_loan_ticket ||
            a.mutable_paths != b.mutable_paths ||
            a.subobjects != b.subobjects ||
            a.class_fields != b.class_fields ||
            a.class_array_fields != b.class_array_fields ||
            a.final_fields != b.final_fields ||
            a.public_fields != b.public_fields ||
            a.moved_fields != b.moved_fields)
            return false;
    }
    return true;
}

} // namespace oreslang::native_ownership
