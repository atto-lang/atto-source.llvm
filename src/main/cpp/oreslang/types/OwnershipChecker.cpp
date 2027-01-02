#include "oreslang/types/OwnershipChecker.hpp"
#include "oreslang/types/StructuralFormalResolution.hpp"
#include "oreslang/types/ActorSendOrder.hpp"
#include "oreslang/types/NativeOwnershipJoin.hpp"
#include "oreslang/types/PointerIntOwnership.hpp"
#include "oreslang/types/NativeClassLayout.hpp"
#include "oreslang/frontend/ArraySignatures.hpp"
#include "oreslang/types/NativeSumTypes.hpp"
#include "oreslang/frontend/AstNames.hpp"
#include "oreslang/frontend/CallableSelector.hpp"
#include "oreslang/types/OwnershipCfg.hpp"

#include <algorithm>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace oreslang {

// Select a callable by name+explicit-arity before validating loan/type contracts.
namespace {

using Mode = Parameter::Mode;
using Functions = std::unordered_map<std::string, const Function*>;

using LocalOwnership = native_ownership::LocalOwnership;
using Locals = native_ownership::Locals;
using native_ownership::falls_through;
using native_ownership::join_affine_state;
using native_ownership::moved_since;
using native_ownership::same_affine_state;

[[noreturn]] void reject(const Expression& expr, const std::string& reason) {
    throw std::runtime_error(reason + " at byte " + std::to_string(expr.offset));
}

LocalOwnership& local(const Expression& expr, Locals& locals) {
    auto it = locals.find(expr.name);
    if (it == locals.end())
        reject(expr, "internal ownership error: undeclared parameter '" + expr.name + "'");
    return it->second;
}

// A live owner that somebody can still use through a loan stays where it is.
void require_no_loan(const LocalOwnership& owner, const std::string& name, std::size_t offset) {
    if (owner.mode == Mode::Value && !owner.moved && (owner.shared_loans || owner.exclusive_loan))
        throw std::runtime_error("E_BORROW: '" + name + "' cannot be given away while a loan of it "
            "is still used at byte " + std::to_string(offset));
}

void check_value(const Expression& expr, Locals& locals, const Functions& functions);
void check_pure_guard(const Expression& expr, Locals& locals, const Functions& functions);

void consume_nominal_owner(const Expression& value, Locals& locals) {
    if (value.kind != Expression::Kind::Variable)
        reject(value, "nominal ownership transfer requires a named owner");
    auto& owner = local(value, locals);
    if ((owner.class_name.empty() && !owner.int_array && !owner.nominal_sum_owner) ||
            owner.mode != Mode::Value || owner.moved || owner.exclusive_loan || owner.shared_loans ||
            !owner.moved_fields.empty())
        reject(value, "nominal transfer requires a live unique complete owner");
    owner.moved = true;
}

void check_nominal_payload(const Expression& value, Locals& locals, const Functions& functions) {
    if (value.kind == Expression::Kind::RecordConstruct) {
        for (const auto& argument : value.arguments) {
            if (argument->kind == Expression::Kind::RecordConstruct) {
                check_nominal_payload(*argument, locals, functions);
            } else if (argument->kind == Expression::Kind::ArrayConstruct) {
                continue; // exact owning constructor field independently checked
            } else if (argument->kind == Expression::Kind::Take && argument->left &&
                    argument->left->kind == Expression::Kind::Variable) {
                auto& owner = local(*argument->left, locals);
                if (!owner.class_name.empty() || owner.int_array || owner.nominal_sum_owner)
                    consume_nominal_owner(*argument->left, locals);
                else check_value(*argument, locals, functions);
            } else {
                check_value(*argument, locals, functions);
            }
        }
    } else if (value.kind == Expression::Kind::Take && value.left &&
            value.left->kind == Expression::Kind::Variable) {
        consume_nominal_owner(*value.left, locals);
    } else if (value.kind == Expression::Kind::Call || value.kind == Expression::Kind::SumAccess) {
        check_value(value, locals, functions);
    } else {
        reject(value, "nominal sum requires a fresh success payload or explicit take!");
    }
}

LocalOwnership& checked_field(const std::string& receiver, const std::string& field,
                               std::size_t offset, Locals& locals) {
    auto found = locals.find(receiver);
    if (found == locals.end() || found->second.class_name.empty() ||
            found->second.class_fields.count(field) == 0)
        throw std::runtime_error("unknown class field or receiver at byte " + std::to_string(offset));
    // This is the lexical accessibility set for the currently checked frame.
    // Only methods of this exact nominal class receive its private fields;
    // forwarding a receiver to an ordinary function does not forward privilege.
    if (!found->second.public_fields.count(field))
        throw std::runtime_error("ownership violation: private class field '" +
                                 found->second.class_name + "." + field +
                                 "' is not accessible at byte " + std::to_string(offset));
    if (found->second.moved)
        throw std::runtime_error("ownership violation: use-after-move class field at byte " +
                                 std::to_string(offset));
    return found->second;
}

// An array handle is never an i64 source value; resolve its owned place.
LocalOwnership& array_owner(const Expression& receiver, Locals& locals, bool write) {
    const auto place = native_place(receiver);
    Expression root_expression; root_expression.kind = Expression::Kind::Variable; root_expression.name = place.first;
    const Expression* root = &root_expression;
    const std::string& field = place.second;
    auto it = locals.find(root->name);
    if (it == locals.end())
        reject(receiver, "native Array<int> operation requires a live owner");
    if (it->second.moved)
        reject(receiver, "ownership violation: use-after-move Array<int> owner");
    auto& owner = it->second;
    const bool valid = field.empty() ? owner.int_array :
        !owner.class_name.empty() && owner.class_array_fields.count(field);
    if (!field.empty() && valid && !owner.public_fields.count(field))
        reject(receiver, "ownership violation: private class field is not accessible");
    if (!valid || (!field.empty() && owner.moved_fields.count(field))) {
        if (field.empty())
            reject(receiver, write
                ? "ownership violation: Array<int> mutation requires live let mut owner"
                : "native Array<int> operation requires a live array owner");
        reject(receiver, "native Array<int> operation requires an owned Array<int> place");
    }
    if (write && !field.empty() && !owner.mutable_paths.count(field)) reject(receiver, "ownership violation: array mutation crosses readonly nested field");
    if (owner.mode == Mode::Borrow && write)
        reject(receiver, "ownership violation: Array<int> cannot be accessed through a borrowed class");
    if (owner.exclusive_loan || (write && owner.shared_loans))
        reject(receiver, "ownership violation: Array<int> conflicts with active class loan");
    if (write && owner.mode == Mode::Value && !owner.mutable_owner)
        reject(receiver, "ownership violation: Array<int> mutation requires live let mut owner");
    return owner;
}

struct Loan {
    std::string name;
    bool exclusive = false;
    bool projected_scalar_field = false;
    std::string projected_class;
    // Empty means a conservative root-wide loan.
    std::string direct_field;
    std::size_t ticket = 0;
};

// Every loan, however it is taken, needs a ticket: release() refuses one without.
std::size_t issue_loan_ticket(const Expression& expr, LocalOwnership& source, bool exclusive) {
    if (source.next_loan_ticket == std::numeric_limits<std::size_t>::max())
        reject(expr, "internal ownership error: loan identity space exhausted");
    const std::size_t ticket = source.next_loan_ticket;
    auto& live = exclusive ? source.live_exclusive_tickets : source.live_shared_tickets;
    if (!live.insert(ticket).second)
        reject(expr, "internal ownership error: duplicate loan identity");
    ++source.next_loan_ticket;
    return ticket;
}

// Loan of a whole array, for the array itself or for one of its elements.
std::size_t take_array_loan(const Expression& expr, LocalOwnership& owner, bool exclusive) {
    const std::size_t ticket = issue_loan_ticket(expr, owner, exclusive);
    if (exclusive) owner.exclusive_loan = true;
    else ++owner.shared_loans;
    return ticket;
}

// Only named scalar storage and admitted scalar-class layouts are addressable.
// A call loan lasts through evaluation of every later argument and the call.
// Reborrows retain the caller's provenance; shared-to-exclusive escalation,
// temporary loans, escaping references and unsupported projections fail closed.
Loan acquire(const Expression& expr, Mode expected, Locals& locals) {
    const bool exclusive = expr.kind == Expression::Kind::BorrowMut;
    if (expr.kind != Expression::Kind::Borrow &&
        expr.kind != Expression::Kind::BorrowMut)
        reject(expr, expected == Mode::BorrowMut
            ? "E_BORROW_MUT_REQUIRED: borrowed argument requires explicit rt borrow or rt mut borrow"
            : "borrowed argument requires explicit rt borrow or rt mut borrow");
    if ((expected == Mode::BorrowMut) != exclusive)
        reject(expr, "borrow mode does not match borrowed parameter");
    if (!expr.left)
        reject(expr, "native borrow requires an addressable named int parameter");
    const Expression* root = expr.left.get();
    std::string projection;
    if (root->kind == Expression::Kind::Field) {
        const auto place = native_place(*root);
        projection = place.second;
        while (root->kind == Expression::Kind::Field) root = root->left.get();
        LocalOwnership& projected_owner = checked_field(place.first, projection, expr.offset, locals);
        if (exclusive && !projected_owner.mutable_paths.count(projection)) reject(expr, "ownership violation: mutable projection crosses final or readonly field");
        if (!projected_owner.subobjects.count(projection) && (projected_owner.class_array_fields.count(projection) ||
                (exclusive && !projected_owner.class_array_fields.empty())))
            reject(expr, "ownership violation: native projected borrow requires primitive-only class fields or a readonly scalar slot");
        if (projected_owner.moved_fields.count(projection)) reject(expr, "ownership violation: cannot borrow a moved class field");
    }
    if (root->kind != Expression::Kind::Variable)
        reject(expr, "native borrow requires an addressable named int parameter");
    LocalOwnership& source = local(*root, locals);
    if (source.native_box_i64 || root->native_box_read)
        reject(expr, "ATTO_BOX_MAIN_V1_REJECT: borrowed Box<int> reference requires typed borrow lowering");
    if (source.int_array)
        reject(expr, "ownership violation: native Array<int> cannot be borrowed or escaped");
    // A borrowed parameter has a caller-held lifetime and already carries
    // provenance to addressable i64 storage. A nested call can temporarily
    // reborrow that same storage, but it cannot strengthen a shared borrow
    // into a mutable one. Its new loan ends at that nested call's return.
    if (source.heap_owned && exclusive)
        reject(expr, "ownership violation: native owned int mutable borrow needs handle-aware writeback");
    if (source.mode == Mode::Borrow && exclusive)
        reject(expr, "E_BORROW: cannot mutably reborrow shared parameter '" + root->name + "'");
    if (exclusive && source.mode == Mode::Value && !source.mutable_owner)
        reject(expr, "cannot mutably borrow immutable owner '" + root->name + "'");
    if (source.moved)
        reject(expr, (source.class_name.empty()
            ? "borrow of explicitly moved int '" : "E_MOVED: ownership violation: borrow of moved class '")
            + root->name + "'");
    if (!source.class_name.empty() && !source.moved_fields.empty())
        reject(expr, "ownership violation: cannot borrow a partially moved class '" +
            root->name + "'");
    // Only direct, primitive fields of a local value with a flat layout
    // qualify. Borrowed receivers and any nested/array layout retain the
    // root-wide policy; no dynamic disjointness assumption is introduced.
    const bool direct = !projection.empty() && expr.left->kind == Expression::Kind::Field &&
        expr.left->left && expr.left->left->kind == Expression::Kind::Variable &&
        source.mode == Mode::Value && !source.record_view &&
        source.subobjects.empty() && source.class_array_fields.empty();
    bool conflict = source.exclusive_loan || (exclusive && source.shared_loans != 0);
    if (direct) {
        std::size_t direct_shared_count = 0;
        for (const auto& entry : source.direct_shared_loans)
            direct_shared_count += entry.second;
        const bool root_exclusive = source.exclusive_loan && source.direct_exclusive_loans.empty();
        const bool root_shared = source.shared_loans != direct_shared_count;
        conflict = root_exclusive || source.direct_exclusive_loans.count(projection) ||
            (exclusive && (root_shared || source.direct_shared_loans.count(projection)));
    }
    if (conflict)
        reject(expr, "E_BORROW: conflicting active native borrow of '" + root->name + "'");
    // Reserve the identity before mutating loan counters: insertion can
    // allocate, and failure must leave the source state unchanged.
    const std::size_t ticket = issue_loan_ticket(expr, source, exclusive);
    if (exclusive) {
        source.exclusive_loan = true;
        if (direct) source.direct_exclusive_loans.insert(projection);
    } else {
        ++source.shared_loans;
        if (direct) ++source.direct_shared_loans[projection];
    }
    const auto child = source.subobjects.find(projection);
    return {root->name, exclusive, !projection.empty() && child == source.subobjects.end(),
        child == source.subobjects.end() ? std::string{} : child->second,
        direct ? projection : std::string{}, ticket};
}

void release(const Loan& loan, Locals& locals) {
    auto& source = locals.at(loan.name);
    // Validate the specific live ticket, not merely the total loan count, so a
    // repeated or forged release is caught while other loans are still live.
    if (loan.exclusive) {
        if (!source.exclusive_loan || source.live_exclusive_tickets.erase(loan.ticket) != 1)
            throw std::logic_error("internal ownership error: releasing inactive exclusive loan");
        if (!loan.direct_field.empty()) {
            if (source.direct_exclusive_loans.erase(loan.direct_field) != 1)
                throw std::runtime_error("internal native direct exclusive loan accounting");
            source.exclusive_loan = !source.direct_exclusive_loans.empty();
        } else {
            source.exclusive_loan = false;
        }
    } else {
        if (source.shared_loans == 0 || source.live_shared_tickets.erase(loan.ticket) != 1)
            throw std::logic_error("internal ownership error: releasing inactive shared loan");
        --source.shared_loans;
        if (!loan.direct_field.empty()) {
            auto slot = source.direct_shared_loans.find(loan.direct_field);
            if (slot == source.direct_shared_loans.end() || slot->second == 0)
                throw std::runtime_error("internal native direct shared loan accounting");
            if (--slot->second == 0) source.direct_shared_loans.erase(slot);
        }
    }
}

void check_call(const Expression& expr, Locals& locals, const Functions& functions,
                LocalOwnership* scalar_view = nullptr) {
    const auto found = functions.find(native_function_slot(expr.name, expr.arguments.size()));
    if (found == functions.end())
        reject(expr, "internal ownership error: unresolved function");
    const auto& parameters = found->second->parameters;
    if (found->second->borrowed_scalar_result && !scalar_view)
        reject(expr, "E_BORROW: bind a borrowed field result to an immutable local before reading it");
    if (parameters.size() != expr.arguments.size())
        reject(expr, "internal ownership error: call arity mismatch");

    // Preserve the full set of argument loans until the call has completed.
    // Nested calls observe outstanding outer-call loans. Evaluation is
    // strictly left-to-right, matching the LLVM emitter.
    if (!expr.argument_names.empty() &&
            expr.argument_names.size() != expr.arguments.size())
        reject(expr, "invalid native named call argument layout");

    std::vector<Loan> loans;
    // Allocate before taking any loan so an allocation failure cannot leave
    // a partially reserved set of lexical call-argument loans behind.
    loans.reserve(expr.arguments.size());
    std::vector<bool> assigned(parameters.size(), false);
    std::size_t positional = 0;
    bool named_seen = false;
    try {
    for (std::size_t i = 0; i < expr.arguments.size(); ++i) {
        Expression& argument = *expr.arguments[i];
        const std::string label = expr.argument_names.empty()
                ? std::string{} : expr.argument_names[i];
        std::size_t formal = positional;
        if (!label.empty()) {
            named_seen = true;
            formal = 0;
            while (formal < parameters.size() &&
                   parameters[formal].name != label) ++formal;
            if (formal == parameters.size())
                reject(argument, "ownership violation: unknown named parameter '" + label + "'");
        } else {
            if (named_seen)
                reject(argument, "ownership violation: positional argument after named argument");
            ++positional;
        }
        if (formal >= parameters.size() || assigned[formal])
            reject(argument, "ownership violation: duplicate named parameter binding");
        assigned[formal] = true;

        // Acquire loans in *lexical source order* while using the target
        // parameter's ownership mode. A later argument must observe earlier
        // mutable/shared loans even if its formal slot is numerically lower.
        const Parameter& parameter = parameters[formal];
        // borrow! at a call lends what the parameter declares: a write loan for a
        // mut parameter. The loan checks below still decide whether the caller may
        // lend the value for writing.
        if (lends_for_writing(argument, parameter)) argument.kind = Expression::Kind::BorrowMut;
        if (parameter.int_array) {
            const bool exclusive = parameter.mode == Mode::BorrowMut;
            if (parameter.mode == Mode::Value)
                reject(argument, "array formal must carry checked loan authority");
            if (argument.kind == Expression::Kind::ArrayConstruct) {
                if (exclusive) reject(argument, "Array.of temporary requires a read formal");
                for (const auto& element : argument.arguments) check_value(*element, locals, functions);
                argument.native_array_loan = true;
                continue;
            }
            if (argument.kind != Expression::Kind::Borrow && argument.kind != Expression::Kind::BorrowMut) {
                if (exclusive || (argument.kind != Expression::Kind::Variable &&
                                  argument.kind != Expression::Kind::Field))
                    reject(argument, "array call requires a named owner or explicit mutable loan");
                auto original = std::make_unique<Expression>(std::move(argument));
                argument = Expression{};
                argument.kind = Expression::Kind::Borrow; argument.offset = original->offset;
                argument.left = std::move(original);
            }
            if (!argument.left || (argument.kind == Expression::Kind::BorrowMut) != exclusive)
                reject(argument, "array call loan mode mismatch");
            auto& owner = array_owner(*argument.left, locals, exclusive);
            const auto root = native_place(*argument.left).first;
            const std::size_t ticket = take_array_loan(argument, owner, exclusive);
            argument.native_array_loan = true;
            loans.push_back({root, exclusive, false, {}, {}, ticket});
            continue;
        }
        // A new object may also go to a formal that writes it: nobody else has it.
        if (!parameter.class_name.empty() && (parameter.mode == Mode::Borrow ||
                (parameter.mode == Mode::BorrowMut && parameter.receives_owner &&
                 (argument.kind == Expression::Kind::RecordConstruct || argument.kind == Expression::Kind::Call)))) {
            const Expression* fresh = argument.kind == Expression::Kind::Borrow ? argument.left.get() : &argument;
            if (fresh && (fresh->kind == Expression::Kind::Call || fresh->kind == Expression::Kind::RecordConstruct ||
                          (fresh->kind == Expression::Kind::SumAccess && !fresh->nominal_sum_payload.empty()))) {
                check_nominal_payload(*fresh, locals, functions);
                if (argument.kind != Expression::Kind::Borrow) {
                    auto original = std::make_unique<Expression>(std::move(argument));
                    argument = Expression{};
                    argument.kind = Expression::Kind::Borrow;
                    argument.offset = original->offset;
                    argument.left = std::move(original);
                }
                argument.temporary_class_loan = true;
                continue;
            }
        }
        if (parameter.mode == Mode::Value) {
            if (!parameter.class_name.empty()) {
                if (!parameter.takes_owner)
                    reject(argument, "ownership violation: by-value class parameters require move/drop lowering");
                if (argument.kind == Expression::Kind::Take && argument.left &&
                        argument.left->kind == Expression::Kind::Variable) {
                    auto& source = local(*argument.left, locals);
                    require_no_loan(source, argument.left->name, argument.offset);
                    if (source.class_name != parameter.class_name || source.mode != Mode::Value ||
                            source.moved || source.exclusive_loan || source.shared_loans ||
                            !source.moved_fields.empty() || !source.class_array_fields.empty() ||
                            !source.subobjects.empty() || source.record_view)
                        reject(argument, source.moved ? "ownership violation: use-after-move of class '" +
                            argument.left->name + "'" : "ownership violation: take! call requires a live unborrowed owner");
                    source.moved = true;
                } else if (argument.kind == Expression::Kind::RecordConstruct &&
                        argument.name == parameter.class_name) {
                    for (const auto& arg : argument.arguments) check_value(*arg, locals, functions);
                } else if (argument.kind == Expression::Kind::Call) {
                    check_nominal_payload(argument, locals, functions); // the result has no other owner
                } else {
                    reject(argument, "ownership violation: consuming nominal argument requires a fresh value or explicit take! owner");
                }
                argument.consumed_class_argument = true;
            } else {
                check_value(argument, locals, functions);
            }
        } else {
            // Bounded forwarding of an existing class formal normalizes to
            // an explicit reloan. A mutable destination requires an already
            // exclusive incoming loan; no owner or readonly loan can acquire
            // exclusive authority implicitly.
            if (!parameter.class_name.empty() && parameter.mode == Mode::Borrow &&
                    (argument.kind == Expression::Kind::Variable || argument.kind == Expression::Kind::Field)) {
                // Class read formals implicitly borrow an addressable named
                // owner. Mutable formals still require checked exclusive authority.
                auto original = std::make_unique<Expression>(std::move(argument));
                argument = Expression{};
                argument.kind = Expression::Kind::Borrow;
                argument.offset = original->offset;
                argument.left = std::move(original);
            }
            if (!parameter.class_name.empty() && argument.kind == Expression::Kind::Take) {
                if (!parameter.receives_owner)
                    reject(argument, std::string(parameter.mode == Mode::Borrow
                        ? "E_BORROW: parameter '" : "E_OWNERSHIP: parameter '") + parameter.name +
                        "' only reads its value; declare it rebind or mut to receive ownership");
                if (!argument.left || argument.left->kind != Expression::Kind::Variable)
                    reject(argument, "ownership violation: take! argument requires a named class owner");
                auto& source = local(*argument.left, locals);
                require_no_loan(source, argument.left->name, argument.offset);
                if (source.class_name != parameter.class_name)
                    reject(argument, "ownership violation: take! argument class mismatch");
                if (source.moved)
                    reject(argument, "ownership violation: use-after-move of class '" + argument.left->name + "'");
                if (source.mode != Mode::Value || source.record_view || source.exclusive_loan ||
                        source.shared_loans || !source.moved_fields.empty())
                    reject(argument, "ownership violation: take! argument requires a live unborrowed owner");
                source.moved = true;
                // The body was proved to only use the value, so it runs on the
                // caller's slot, and that slot is released once, as before.
                argument.kind = parameter.mode == Mode::BorrowMut
                    ? Expression::Kind::BorrowMut : Expression::Kind::Borrow;
                argument.moved_class_argument = true;
                continue;
            }
            if (!parameter.class_name.empty() && argument.kind == Expression::Kind::Variable) {
                const auto source = locals.find(argument.name);
                if (source != locals.end() && source->second.incoming_borrow &&
                    source->second.mode != Mode::Value &&
                    (parameter.mode == Mode::Borrow || source->second.mode == Mode::BorrowMut) &&
                    !source->second.record_view && !source->second.class_name.empty() &&
                    !argument.native_box_read) {
                    auto original = std::make_unique<Expression>(std::move(argument));
                    Expression normalized{};
                    normalized.kind = parameter.mode == Mode::BorrowMut
                        ? Expression::Kind::BorrowMut : Expression::Kind::Borrow;
                    normalized.offset = original->offset;
                    normalized.resolved_type = original->resolved_type;
                    normalized.resolved_class = original->resolved_class;
                    normalized.sum_type = original->sum_type;
                    normalized.left = std::move(original);
                    argument = std::move(normalized);
                }
            }
            // Identical lifetime, alias, type and moved-state checks for both
            // spellings. The normalized node also drives ordinary LLVM lowering.
            Loan loan;
            if (argument.left && argument.left->kind == Expression::Kind::ArrayCall &&
                    argument.left->indexed_projection) {
                const auto& element = *argument.left;
                if ((argument.kind != Expression::Kind::Borrow && argument.kind != Expression::Kind::BorrowMut) ||
                        (parameter.mode == Mode::BorrowMut) != (argument.kind == Expression::Kind::BorrowMut) ||
                        !element.left || element.arguments.size() != 1 || element.resolved_class.empty())
                    reject(argument, "array element loan requires a typed nominal projection");
                check_value(*element.arguments.front(), locals, functions);
                const bool exclusive = parameter.mode == Mode::BorrowMut;
                auto& owner = array_owner(*element.left, locals, exclusive);
                const auto place = native_place(*element.left);
                const std::size_t ticket = take_array_loan(argument, owner, exclusive);
                loan = {place.first, exclusive, false, element.resolved_class, {}, ticket};
                element.array_element_loan = true;
            } else {
                loan = acquire(argument, parameter.mode, locals);
            }
            const auto& source = locals.at(loan.name);
            // A class-field projection supplies a borrowed i64 pointer,
            // not a borrowed class pointer. Only proven direct scalar slots
            // can coexist; aggregate reads/moves retain root-wide fencing.
            const std::string actual_class =
                loan.projected_scalar_field ? std::string{} : !loan.projected_class.empty() ? loan.projected_class : source.class_name;
            if (actual_class != parameter.class_name) {
                release(loan, locals);
                reject(argument, "ownership violation: borrowed argument type mismatch");
            }
            loans.push_back(std::move(loan));
        }
    }
    if (scalar_view) {
        // Transfer the verified ticket from the call to the result binding.
        // The existing last-use walk releases it just like a named class
        // loan. Scalar snapshots therefore cannot silently outlive a write.
        if (!found->second->borrowed_scalar_result || loans.size() != 1 ||
                loans.front().exclusive || !loans.front().direct_field.empty() ||
                !loans.front().projected_class.empty())
            reject(expr, "E_BORROW: borrowed field result requires a shared class owner");
        scalar_view->class_loan_root = loans.front().name;
        scalar_view->class_loan_ticket = loans.front().ticket;
        scalar_view->mutable_owner = false;
        loans.pop_back();
    }
    } catch (...) {
        // Preserve the loan-count invariant even if a later argument fails.
        // The compiler currently aborts validation on an error, but future
        // diagnostics/recovery must never observe leaked reservations.
        for (auto it = loans.rbegin(); it != loans.rend(); ++it)
            release(*it, locals);
        throw;
    }
    for (auto it = loans.rbegin(); it != loans.rend(); ++it)
        release(*it, locals);
}

bool potential_string_length(const Expression& expr, const Locals& locals) {
    if (expr.name != "length" || !expr.left) return false;
    const Expression* root = expr.left.get();
    while (root->kind == Expression::Kind::Field && root->left) root = root->left.get();
    if (root->kind != Expression::Kind::Variable) return true;
    const auto owner = locals.find(root->name);
    if (owner == locals.end()) return true;
    const auto place = native_place(expr);
    return !owner->second.class_fields.count(place.second) &&
           !owner->second.subobjects.count(place.second);
}

void check_value(const Expression& expr, Locals& locals, const Functions& functions) {
    switch (expr.kind) {
        case Expression::Kind::ClosedRecur:
            if (!valid_closed_recur(expr)) reject(expr, "E_VALUE_LOOP_PROFILE: invalid closed recur ownership");
            return;
        case Expression::Kind::Integer:
        case Expression::Kind::Boolean:
        case Expression::Kind::String:
            return;
        case Expression::Kind::Console:
            check_value(*expr.left, locals, functions);
            for (const auto& arg : expr.arguments)
                check_value(*arg, locals, functions);
            return;
        case Expression::Kind::Variable: {
            LocalOwnership& source = local(expr, locals);
            if (source.moved)
                reject(expr, "E_MOVED: use of explicitly moved int '" + expr.name + "'");
            if (source.exclusive_loan)
                reject(expr, "read conflicts with active mutable borrow of '" + expr.name + "'");
            if (source.native_box_i64 && !expr.native_box_read)
                reject(expr, "ATTO_BOX_MAIN_V1_REJECT: Box<int> is non-Copy; only .get() is admitted");
            if (expr.native_box_read && !source.native_box_i64)
                reject(expr, "ATTO_BOX_MAIN_V1_REJECT: .get() requires authenticated Box<int> owner");
            if (source.int_array)
                reject(expr, "ownership violation: native Array<int> is non-Copy and cannot escape");
            if (!source.class_name.empty())
                reject(expr, "ownership violation: class is non-Copy; use an explicit borrow");
            if (source.nominal_sum_owner)
                reject(expr, "ownership violation: nominal sum owner requires a query, unwrap or explicit take!");
            return;
        }
        case Expression::Kind::Field: {
            if ((expr.array_element_field_read && expr.left && expr.left->indexed_projection) ||
                    (expr.temporary_record_field_read && expr.left && expr.left->kind == Expression::Kind::Call)) {
                check_value(*expr.left, locals, functions);
                return;
            }
            if (potential_string_length(expr, locals)) {
                check_value(*expr.left, locals, functions);
                return; // nominal checker must prove a String receiver
            }
            if (expr.name == "size" && expr.left &&
                    expr.left->kind == Expression::Kind::Field) {
                array_owner(*expr.left, locals, false);
                return;
            }
            if (expr.left && expr.left->kind == Expression::Kind::Variable) {
                const auto found = locals.find(expr.left->name);
                if (found != locals.end() && found->second.int_array) {
                    if (found->second.moved)
                        reject(expr, "ownership violation: use-after-move Array<int> owner");
                    if (expr.name != "size")
                        reject(expr, "ownership violation: only Array<int>.size is readable");
                    array_owner(*expr.left, locals, false);
                    return;
                }
            }
            const auto place = native_place(expr);
            const auto& source = checked_field(place.first, place.second, expr.offset, locals);
            if (source.class_array_fields.count(place.second)) reject(expr, "ownership violation: Array<int> field is non-Copy and cannot escape");
            if (source.subobjects.count(place.second)) reject(expr, "ownership violation: nested class field is non-Copy; use an explicit borrow");
            if (source.moved_fields.count(place.second)) reject(expr, "ownership violation: use-after-move class field");
            // An in-flight exclusive call loan freezes its actual direct
            // scalar slot, not a distinct scalar sibling of the same flat
            // local value. All root-wide loans and unknown layouts remain
            // conservative. Destructive reads are separately fenced by Take.
            const bool disjoint_direct_read = expr.left &&
                expr.left->kind == Expression::Kind::Variable &&
                source.mode == Mode::Value && !source.record_view &&
                source.subobjects.empty() && source.class_array_fields.empty() &&
                !source.direct_exclusive_loans.empty() &&
                !source.direct_exclusive_loans.count(place.second);
            if (source.exclusive_loan && !disjoint_direct_read)
                reject(expr, "ownership violation: field read conflicts with active mutable borrow");
            return;
        }
        case Expression::Kind::Copy:
        case Expression::Kind::DeepCopy:
        case Expression::Kind::Share:
        case Expression::Kind::Cast: // Cast is checked static identity, but operand may move.
        case Expression::Kind::Abs:
        case Expression::Kind::Negate:
        case Expression::Kind::CheckedI32:
        case Expression::Kind::CheckRefinement:
        case Expression::Kind::LogicalNot:
            check_value(*expr.left, locals, functions);
            return;
        case Expression::Kind::Take: {
            if (expr.left && expr.left->kind == Expression::Kind::Variable &&
                    local(*expr.left, locals).nominal_sum_owner) {
                consume_nominal_owner(*expr.left, locals);
                return;
            }
            if (expr.left && expr.left->native_box_read)
                reject(expr, "ATTO_BOX_MAIN_V1_REJECT: taking Box<int>.get() is not a Box move");
            // The bounded class subset has only trivially destructible i64
            // fields. Lowering a field take as a load is valid only because
            // checker state invalidates that place until an explicit write.
            check_value(*expr.left, locals, functions);
            if (expr.left->kind == Expression::Kind::Variable) {
                LocalOwnership& source = local(*expr.left, locals);
                if (source.mode != Mode::Value)
                    reject(expr, "cannot rt take through a borrowed parameter");
                // Experimental native owned-i64 values transfer the scalar,
                // drop their old heap slot immediately and disarm the
                // generated exit-time drop flag. The emitted native backend
                // must keep that conditional flag in sync with this move.
                if (source.exclusive_loan || source.shared_loans != 0)
                    reject(expr, "cannot move int while borrow is active");
                source.moved = true;
            } else if (expr.left->kind == Expression::Kind::Field) {
                const Expression& field = *expr.left;
                // Nested array.size and other projections are not direct
                // owned class field places for destructive rt take.
                if (!field.left || field.left->kind != Expression::Kind::Variable)
                    reject(expr, "native rt take requires a direct named class field");
                LocalOwnership& source = checked_field(
                    field.left->name, field.name, field.offset, locals);
                if (source.final_fields.count(field.name))
                    reject(expr, "ownership violation: cannot take final class field");
                if (source.mode != Mode::Value)
                    reject(expr, "ownership violation: cannot take a class field through a borrowed parameter");
                if (source.exclusive_loan || source.shared_loans != 0)
                    reject(expr, "ownership violation: cannot take a class field with active loans");
                source.moved_fields.insert(field.name);
            }
            return;
        }
        case Expression::Kind::Add:
        case Expression::Kind::Subtract:
        case Expression::Kind::Multiply:
        case Expression::Kind::Divide:
        case Expression::Kind::DivideQuantity:
        case Expression::Kind::Remainder:
        case Expression::Kind::ShiftLeft:
        case Expression::Kind::ShiftRight:
        case Expression::Kind::ShiftUnsignedRight:
        case Expression::Kind::Modulo:
        case Expression::Kind::BitAnd:
        case Expression::Kind::BitOr:
        case Expression::Kind::BitXor:
        case Expression::Kind::Equal:
        case Expression::Kind::NotEqual:
        case Expression::Kind::Less:
        case Expression::Kind::LessEqual:
        case Expression::Kind::Greater:
        case Expression::Kind::GreaterEqual:
        case Expression::Kind::LogicalXor:
        case Expression::Kind::OverflowCatch: // both sides only read
            check_value(*expr.left, locals, functions);
            check_value(*expr.right, locals, functions);
            return;
        case Expression::Kind::LogicalAnd:
        case Expression::Kind::LogicalOr: {
            check_value(*expr.left, locals, functions);
            Locals skipped = locals;
            Locals evaluated = locals;
            check_value(*expr.right, evaluated, functions);
            if (!same_affine_state(skipped, evaluated))
                reject(expr, "ownership violation: short-circuit CFG predecessor ownership mismatch");
            locals = std::move(skipped);
            return;
        }
        case Expression::Kind::Conditional: {
            if (expr.condition)
                check_value(*expr.condition, locals, functions);
            else {
                check_pure_guard(*expr.condition_lhs, locals, functions);
                check_pure_guard(*expr.condition_rhs, locals, functions);
            }
            Locals when_true = locals;
            Locals when_false = locals;
            check_value(*expr.when_true, when_true, functions);
            check_value(*expr.when_false, when_false, functions);
            if (!same_affine_state(when_true, when_false))
                reject(expr, "ownership violation: ternary CFG predecessor ownership mismatch");
            locals = std::move(when_true);
            return;
        }
        case Expression::Kind::ArrayCall: {
            if (expr.name == "to_string") {
                if (!expr.left || !expr.arguments.empty())
                    reject(expr, "native to_string requires one value");
                check_value(*expr.left, locals, functions);
                return;
            }
            if (expr.name == "contains_literal" || expr.name == "starts_with" ||
                    expr.name == "replace_literal") {
                const std::size_t arity = expr.name == "replace_literal" ? 2 : 1;
                if (!expr.left || expr.arguments.size() != arity)
                    reject(expr, "wrong String literal operation arity");
                check_value(*expr.left, locals, functions);
                for (const auto& argument : expr.arguments)
                    check_value(*argument, locals, functions);
                return;
            }
            if (!expr.left)
                reject(expr, "native Array<int> operation requires a named owner");
            array_owner(*expr.left, locals, false);
            if ((expr.name != "get" && expr.name != "get_copy") ||
                    expr.arguments.size() != 1)
                reject(expr, "native Array<int> expression supports only get(index) or checked get_copy(index)");
            if (expr.name == "get_copy" && expr.sum_type != "Option<int>")
                reject(expr, "Array.get_copy requires proven Option<int> sum authority");
            check_value(*expr.arguments[0], locals, functions);
            return;
        }
        case Expression::Kind::ArrayConstruct:
            reject(expr, "native fresh Array<T> requires an ownership-aware constructor destination");
        case Expression::Kind::SumConstruct:
            if (!expr.nominal_sum_payload.empty() && (expr.name == "Some" || expr.name == "Ok")) {
                if (expr.arguments.size() != 1)
                    reject(expr, "nominal success payload requires one owner");
                check_nominal_payload(*expr.arguments.front(), locals, functions);
                return;
            }
            for (const auto& arg : expr.arguments) check_value(*arg, locals, functions);
            return;
        case Expression::Kind::SumAccess:
            if (!expr.nominal_sum_payload.empty() && expr.left &&
                    expr.left->kind == Expression::Kind::Variable) {
                auto& owner = local(*expr.left, locals);
                if (!owner.nominal_sum_owner || owner.moved || owner.exclusive_loan)
                    reject(expr, "nominal sum operation requires live owned tagged value");
                const bool query = expr.name == "is_some" || expr.name == "is_none" ||
                    expr.name == "is_ok" || expr.name == "is_err";
                if (!query) consume_nominal_owner(*expr.left, locals);
            } else if (expr.left) {
                check_value(*expr.left, locals, functions);
            }
            for (const auto& arg : expr.arguments) check_value(*arg, locals, functions);
            return;
        case Expression::Kind::RecordConstruct:
            if (expr.left) check_value(*expr.left, locals, functions);
            for (const auto& arg : expr.arguments) check_value(*arg, locals, functions);
            return;
        case Expression::Kind::Call:
            if (functions.at(native_function_slot(expr.name, expr.arguments.size()))->returns_void)
                reject(expr, "void call cannot be used as an int expression");
            check_call(expr, locals, functions);
            return;
        case Expression::Kind::Borrow:
        case Expression::Kind::BorrowMut:
            reject(expr, "borrowed reference may only be passed to a borrowed parameter");
    }
    reject(expr, "invalid native ownership expression kind");
}

// Guard conditions must not mutate ownership or execute calls with hidden
// effects. A taken return has its own ownership snapshot and cannot poison
// the distinct fallthrough path. This is *not* general branch-lifetime proof.
void check_pure_guard(const Expression& expr, Locals& locals, const Functions& functions) {
    switch (expr.kind) {
        case Expression::Kind::ClosedRecur:
            reject(expr, "closed recur is not admitted as a pure guard");
        case Expression::Kind::OverflowCatch:
            reject(expr, "overflow catch is not admitted as a pure guard");
        case Expression::Kind::Integer:
        case Expression::Kind::Boolean:
        case Expression::Kind::String:
        case Expression::Kind::Variable:
        case Expression::Kind::Field:
            check_value(expr, locals, functions);
            return;
        case Expression::Kind::Abs:
        case Expression::Kind::Negate:
        case Expression::Kind::LogicalNot:
        case Expression::Kind::Cast:
        case Expression::Kind::Copy:
        case Expression::Kind::DeepCopy:
        case Expression::Kind::Share:
            check_pure_guard(*expr.left, locals, functions);
            return;
        case Expression::Kind::Add:
        case Expression::Kind::Subtract:
        case Expression::Kind::Multiply:
        case Expression::Kind::Divide:
        case Expression::Kind::DivideQuantity:
        case Expression::Kind::Remainder:
        case Expression::Kind::ShiftLeft:
        case Expression::Kind::ShiftRight:
        case Expression::Kind::ShiftUnsignedRight:
        case Expression::Kind::Modulo:
        case Expression::Kind::BitAnd:
        case Expression::Kind::BitOr:
        case Expression::Kind::BitXor:
        case Expression::Kind::Equal:
        case Expression::Kind::NotEqual:
        case Expression::Kind::Less:
        case Expression::Kind::LessEqual:
        case Expression::Kind::Greater:
        case Expression::Kind::GreaterEqual:
        case Expression::Kind::LogicalAnd:
        case Expression::Kind::LogicalOr:
        case Expression::Kind::LogicalXor:
            check_pure_guard(*expr.left, locals, functions);
            check_pure_guard(*expr.right, locals, functions);
            return;
        case Expression::Kind::Conditional:
            if (expr.condition) check_pure_guard(*expr.condition, locals, functions);
            else {
                check_pure_guard(*expr.condition_lhs, locals, functions);
                check_pure_guard(*expr.condition_rhs, locals, functions);
            }
            check_pure_guard(*expr.when_true, locals, functions);
            check_pure_guard(*expr.when_false, locals, functions);
            return;
        case Expression::Kind::ArrayCall:
            // Read-only String predicates are admissible in guarded returns.
            if ((expr.name == "contains_literal" || expr.name == "starts_with") && expr.left &&
                    expr.arguments.size() == 1) {
                check_pure_guard(*expr.left, locals, functions);
                check_pure_guard(*expr.arguments.front(), locals, functions);
                return;
            }
            reject(expr, "native guarded condition cannot call an impure member");
        case Expression::Kind::Take:
        case Expression::Kind::Call:
        case Expression::Kind::SumConstruct:
        case Expression::Kind::SumAccess:
        case Expression::Kind::ArrayConstruct:
        case Expression::Kind::RecordConstruct:
        case Expression::Kind::Borrow:
        case Expression::Kind::BorrowMut:
        case Expression::Kind::Console:
            reject(expr, "native guarded condition must be pure and cannot move, call or borrow");
        case Expression::Kind::CheckedI32:
        case Expression::Kind::CheckRefinement:
            break;
    }
    reject(expr, "unsupported guarded condition");
}

// Only primitive stack int reads are safe in the initial caught-throw CFG.
// A syntactically pure Array<int>.size or heap-owned int read still invokes
// native runtime functions and therefore lacks a nonthrowing proof.
void check_caught_throw_scalar_read(const Expression& expr, Locals& locals,
                                   const Functions& functions) {
    switch (expr.kind) {
        case Expression::Kind::String:
        case Expression::Kind::Console:
            reject(expr, "native caught throw cannot own string region effects");
        case Expression::Kind::Integer:
        case Expression::Kind::Boolean:
            return;
        case Expression::Kind::Variable: {
            const auto& place = local(expr, locals);
            if (place.heap_owned || place.int_array || !place.class_name.empty())
                reject(expr, "native caught throw scalar read requires stack i64");
            check_value(expr, locals, functions);
            return;
        }
        case Expression::Kind::Field: {
            if (!expr.left || expr.left->kind != Expression::Kind::Variable)
                reject(expr, "native caught throw scalar read requires direct named field");
            const auto& place = local(*expr.left, locals);
            if (place.heap_owned || place.int_array ||
                    place.class_array_fields.count(expr.name))
                reject(expr, "native caught throw scalar read requires stack i64");
            check_value(expr, locals, functions);
            return;
        }
        case Expression::Kind::Negate:
        case Expression::Kind::Abs:
        case Expression::Kind::LogicalNot:
        case Expression::Kind::Cast:
            check_caught_throw_scalar_read(*expr.left, locals, functions);
            return;
        case Expression::Kind::Add:
        case Expression::Kind::Subtract:
        case Expression::Kind::Multiply:
        case Expression::Kind::Divide:
        case Expression::Kind::Remainder:
        case Expression::Kind::ShiftLeft:
        case Expression::Kind::ShiftRight:
        case Expression::Kind::ShiftUnsignedRight:
        case Expression::Kind::Modulo:
        case Expression::Kind::BitAnd:
        case Expression::Kind::BitOr:
        case Expression::Kind::BitXor:
        case Expression::Kind::Equal:
        case Expression::Kind::NotEqual:
        case Expression::Kind::Less:
        case Expression::Kind::LessEqual:
        case Expression::Kind::Greater:
        case Expression::Kind::GreaterEqual:
        case Expression::Kind::LogicalAnd:
        case Expression::Kind::LogicalOr:
        case Expression::Kind::LogicalXor:
            check_caught_throw_scalar_read(*expr.left, locals, functions);
            check_caught_throw_scalar_read(*expr.right, locals, functions);
            return;
        case Expression::Kind::Conditional:
            if (expr.condition)
                check_caught_throw_scalar_read(*expr.condition, locals, functions);
            else {
                check_caught_throw_scalar_read(*expr.condition_lhs, locals, functions);
                check_caught_throw_scalar_read(*expr.condition_rhs, locals, functions);
            }
            check_caught_throw_scalar_read(*expr.when_true, locals, functions);
            check_caught_throw_scalar_read(*expr.when_false, locals, functions);
            return;
        default:
            reject(expr, "native caught throw scalar read cannot call, move or borrow");
    }
}

} // namespace

namespace {
thread_local OwnershipCheckOrder* check_order_observer = nullptr;
} // namespace

void set_ownership_check_order_observer(OwnershipCheckOrder* observer) {
    check_order_observer = observer;
}

void validate_i64_ownership(Program& program) {
    // A re-validation attempt must revoke every stale lowering authorization
    // before checking anything. Failed ownership admission therefore cannot
    // leave executable Future-pipeline authority from an earlier pass.
    for (auto& function : program.functions)
        for (auto& pipeline : function.future_pipelines) {
            pipeline.ownership_admitted = false;
            pipeline.ownership_authority_fingerprint = 0;
        }
    reject_unlowered_structural_metadata(program);
    if (check_order_observer) *check_order_observer = OwnershipCheckOrder{true, false, {}};
    if (program.pointer_int_plan) {
        // Pointer<int> cannot be smuggled through an i64 scalar, class or
        // actor plan: only a dedicated nominal pointer HIR is admitted.
        if (!program.functions.empty() || !program.classes.empty() ||
                !program.actors.empty() || !program.imports.empty() ||
                !program.cooperative_loops.empty())
            throw std::runtime_error("Pointer<int> ownership cannot mix scalar or actor IR");
        pointer_int_aot::validate_ownership(*program.pointer_int_plan);
        return;
    }
    Functions functions;
    for (const auto& function : program.functions)
        functions.emplace(native_function_slot(function.name, function.parameters.size()), &function);
    std::unordered_map<std::string, std::unordered_set<std::string>> class_fields;
    std::unordered_map<std::string, std::unordered_set<std::string>> class_arrays;
    std::unordered_map<std::string, std::unordered_set<std::string>> class_finals;
    const NativeClassLayouts layouts(program);
    for (const auto& cls : program.classes) {
        std::unordered_set<std::string> fields, arrays, finals;
        for (const auto& leaf : layouts.at(cls.name).leaves) {
            fields.insert(leaf.path);
            if (leaf.field->int_array) arrays.insert(leaf.path);
            if (leaf.field->final_field) finals.insert(leaf.path);
        }
        for (const auto& child : layouts.at(cls.name).subobjects) { fields.insert(child.first); finals.insert(child.first); }
        class_fields.emplace(cls.name, std::move(fields));
        class_arrays.emplace(cls.name, std::move(arrays));
        class_finals.emplace(cls.name, std::move(finals));
    }
    // The compiler's actor-owned temporary path is narrower than general
    // expression lowering. Check source name resolution and purity *before*
    // emitting any LLVM IR; a syntactically pure but undeclared variable
    // must never reach codegen's value slot lookup.
    for (const auto& actor : program.actors) {
        if (actor.on_message.locals.empty()) continue;
        const auto& method = actor.on_message;
        if (method.parameters.size() != 1)
            throw std::runtime_error(
                "ownership violation: native actor owned locals require one message argument");
        std::unordered_set<std::string> visible;
        visible.insert(method.parameters.front().name);
        for (const auto& field : actor.fields)
            if (!visible.insert(field.name).second)
                throw std::runtime_error(
                    "ownership violation: duplicate actor field/message name");

        std::function<void(const Expression&)> pure;
        pure = [&](const Expression& expr) {
            using K = Expression::Kind;
            if (expr.kind == K::Integer || expr.kind == K::Boolean) return;
            if (expr.kind == K::Variable) {
                if (!visible.count(expr.name))
                    throw std::runtime_error(
                        "ownership violation: actor handler unknown or forward local '" +
                        expr.name + "'");
                return;
            }
            if (expr.kind == K::Negate || expr.kind == K::LogicalNot) {
                if (!expr.left)
                    throw std::runtime_error("ownership violation: missing unary operand");
                pure(*expr.left);
                return;
            }
            if (expr.kind == K::Add || expr.kind == K::Subtract ||
                    expr.kind == K::Multiply || expr.kind == K::Equal ||
                    expr.kind == K::NotEqual || expr.kind == K::Less ||
                    expr.kind == K::LessEqual || expr.kind == K::Greater ||
                    expr.kind == K::GreaterEqual || expr.kind == K::LogicalAnd ||
                    expr.kind == K::LogicalOr || expr.kind == K::LogicalXor ||
                    expr.kind == K::BitXor) {
                if (!expr.left || !expr.right)
                    throw std::runtime_error("ownership violation: missing binary operand");
                pure(*expr.left);
                pure(*expr.right);
                return;
            }
            if (expr.kind == K::Conditional && expr.when_true && expr.when_false &&
                    (expr.condition || (expr.condition_lhs && expr.condition_rhs))) {
                if (expr.condition) pure(*expr.condition);
                if (expr.condition_lhs) pure(*expr.condition_lhs);
                if (expr.condition_rhs) pure(*expr.condition_rhs);
                pure(*expr.when_true);
                pure(*expr.when_false);
                return;
            }
            throw std::runtime_error(
                "ownership violation: actor owned temporary may not call, borrow, move, or escape");
        };
        for (const auto& local : method.locals) {
            if (!local.heap_owned || local.owner_mutable || !local.initializer)
                throw std::runtime_error(
                    "ownership violation: actor scoped local requires immutable owned initializer");
            if (visible.count(local.name))
                throw std::runtime_error(
                    "ownership violation: actor temporary shadows live owner '" +
                    local.name + "'");
            pure(*local.initializer);
            visible.insert(local.name);
        }
        for (const auto& write : method.actor_field_writes)
            pure(*write.expression);
        if (method.result) pure(*method.result);
    }

    // Transfer the whole class's unique places, not individual fields. A source
    // with moved fields or live borrows is rejected before any IR exists.
    auto take_class = [&](const LocalBinding& binding, Locals& locals, LocalOwnership& entry) {
        const auto found = locals.find(binding.move_source);
        if (found == locals.end() || found->second.class_name != binding.class_name)
            throw std::runtime_error("ownership violation: class move type mismatch at byte " +
                std::to_string(binding.offset));
        auto& source = found->second;
        // A class with only final fields, constructed in a nested scope, is
        // held as a shared immutable record instead of an owned slot.
        if (source.record_view)
            throw std::runtime_error("moving immutable record '" + binding.move_source +
                "' requires owned class lowering at byte " + std::to_string(binding.offset));
        require_no_loan(source, binding.move_source, binding.offset);
        if (source.mode != Mode::Value || source.moved ||
                source.exclusive_loan || source.shared_loans != 0 ||
                !source.moved_fields.empty())
            throw std::runtime_error("ownership violation: class move requires live unborrowed owner at byte " +
                std::to_string(binding.offset));
        entry.mutable_paths = source.mutable_paths;
        entry.subobjects = source.subobjects;
        entry.class_fields = source.class_fields;
        entry.class_array_fields = source.class_array_fields;
        entry.final_fields = source.final_fields;
        entry.public_fields = source.public_fields;
        source.moved = true;
    };

    for (const auto& function : program.functions) {
        if (check_order_observer) check_order_observer->functions.push_back(function.name);
        Locals locals;
        // Named loans end after their last use. `live_after` holds the names that
        // can still be used once the current statement is done; it stays empty in
        // a function without named loans, where nothing has to end early.
        std::function<bool(const std::vector<Statement>&)> names_a_loan;
        names_a_loan = [&](const std::vector<Statement>& body) {
            for (const auto& s : body)
                if ((s.branch_local && s.branch_local->named_class_loan) ||
                        names_a_loan(s.then_statements) || names_a_loan(s.else_statements))
                    return true;
            return false;
        };
        auto scalar_view = [&](const LocalBinding& local) {
            const auto* call = local.initializer.get();
            if (!call || call->kind != Expression::Kind::Call) return false;
            const auto callee = functions.find(native_function_slot(call->name, call->arguments.size()));
            return callee != functions.end() && callee->second->borrowed_scalar_result;
        };
        const bool named_loans = names_a_loan(function.statements) ||
            std::any_of(function.locals.begin(), function.locals.end(),
                [&](const LocalBinding& local) { return local.named_class_loan || scalar_view(local); });
        // Deferred and actor effects run out of source order, so in such a
        // function a loan lasts as long as its scope.
        const bool loans_last_for_scope = ast_names::has_defer(function.statements) ||
            !function.caught_throw_defers.empty() || !function.actor_actions.empty() ||
            !function.actor_sends.empty() || !function.actor_field_writes.empty() ||
            !function.future_pipelines.empty() || !function.source_tasks.empty();
        ast_names::Names live_after;
        auto end_loan = [](const std::string& name, Locals& state) {
            auto& loan = state.at(name);
            release({loan.class_loan_root, loan.mode == Mode::BorrowMut, false, loan.class_name, {},
                     loan.class_loan_ticket}, state);
            loan.class_loan_root.clear();
            loan.class_loan_ticket = 0;
        };
        auto end_dead_loans = [&](const ast_names::Names& live, Locals& state) {
            if (!named_loans || loans_last_for_scope) return;
            // Ending a loan of a loan can make the outer one endable too.
            for (bool again = true; again;) {
                again = false;
                for (auto& item : state) {
                    const auto& loan = item.second;
                    if (loan.class_loan_root.empty() || live.count(item.first) ||
                            loan.shared_loans || loan.exclusive_loan) continue;
                    end_loan(item.first, state);
                    again = true;
                }
            }
        };
        auto start_class_loan = [&](const LocalBinding& binding, Locals& state, LocalOwnership& entry) {
            auto& loan_expression = *binding.initializer;
            const bool exclusive = loan_expression.kind == Expression::Kind::BorrowMut;
            const auto loan = acquire(loan_expression, exclusive ? Mode::BorrowMut : Mode::Borrow, state);
            const auto& owner = state.at(loan.name);
            if (owner.class_name != binding.class_name || owner.record_view)
                reject(loan_expression, "E_BORROW: native class loan requires a class owner or an incoming loan");
            entry.class_name = binding.class_name;
            entry.mode = exclusive ? Mode::BorrowMut : Mode::Borrow;
            entry.incoming_borrow = true;
            entry.record_view = false;
            entry.mutable_owner = false;
            entry.class_loan_root = loan.name;
            entry.class_loan_ticket = loan.ticket;
            entry.mutable_paths = owner.mutable_paths;
            entry.subobjects = owner.subobjects;
            entry.class_fields = owner.class_fields;
            entry.class_array_fields = owner.class_array_fields;
            entry.final_fields = owner.final_fields;
            entry.public_fields = owner.public_fields;
        };
        for (const auto& param : function.parameters) {
            if (!param.class_name.empty()) {
                if (!class_fields.count(param.class_name))
                    throw std::runtime_error("unknown parameter class '" + param.class_name + "'");
                // The callee owns the caller's slot and releases nothing, so
                // the class may not hold arrays or other classes.
                if (param.mode == Mode::Value && (!param.takes_owner ||
                        layouts.at(param.class_name).owns_arrays ||
                        !layouts.at(param.class_name).subobjects.empty()))
                    throw std::runtime_error("ownership violation: by-value class parameter '" +
                        param.name + "' requires take! and a class without arrays or nested classes");
                if (param.takes_owner && param.mode != Mode::Value)
                    throw std::runtime_error("ownership violation: take! class formal cannot be borrowed");
            }
            LocalOwnership entry;
            entry.mode = param.mode;
            entry.incoming_borrow = param.mode != Mode::Value;
            // By-value scalar parameters own data that may be lent exclusively;
            // their identifiers remain read-only. Borrowed parameters retain
            // caller loans. Const locals do not gain referent mutability.
            // A rebind formal without mut owns its value but never writes it.
            entry.mutable_owner = param.mode == Mode::Value &&
                (!param.receives_owner || param.writes_referent);
            // Parameter bindings are val slots even for exclusive loans.
            // Referent capability does not grant identifier reassignment.
            entry.class_name = param.class_name;
            entry.int_array = param.int_array;
            if (param.int_array && (param.mode == Mode::Value || !function.generic_parameters.empty()))
                throw std::runtime_error("array formal requires checked nongeneric borrowed ABI");
            if (!param.sum_type.empty() && !native_sum(program, param.sum_type).value_class.empty())
                throw std::runtime_error("nominal sum parameter requires explicit borrowed or consuming ABI");
            if (!param.class_name.empty()) {
                entry.mutable_paths = layouts.mutable_paths(param.class_name);
                entry.subobjects = layouts.at(param.class_name).subobjects;
                entry.class_fields = class_fields.at(param.class_name);
                entry.class_array_fields = class_arrays.at(param.class_name);
                entry.final_fields = class_finals.at(param.class_name);
                entry.public_fields = layouts.accessible(param.class_name, function.method_owner);
            }
            locals.emplace(param.name, std::move(entry));
        }
        for (const auto& pipeline : function.future_pipelines) {
            if (pipeline.plans.empty() ||
                    pipeline.plans.front().input_ownership !=
                        types::pipeline_root_ownership(pipeline.root_consumed))
                throw std::runtime_error(
                    "ownership violation: Future pipeline root ownership proof "
                    "does not match source rt take shape");
            for (std::size_t i = 1; i < pipeline.plans.size(); ++i)
                if (pipeline.plans[i].input_ownership !=
                        types::PipelineInputOwnership::OwnedPipelineValue)
                    throw std::runtime_error(
                        "ownership violation: Future pipeline internal edge "
                        "lost pipeline-owned authority");
            types::validate_future_pipeline_chain(pipeline.plans);
        }
        std::function<void(const Expression&, const std::string&, Locals&)> check_constructor;
        check_constructor = [&](const Expression& expr, const std::string& expected, Locals& state) {
            const auto cls = std::find_if(program.classes.begin(), program.classes.end(),
                [&](const ClassDecl& c) { return c.name == expr.name; });
            if (cls == program.classes.end() || cls->name != expected ||
                    expr.arguments.size() != cls->constructor_parameters.size())
                reject(expr, "record return type/arity mismatch");
            for (std::size_t i = 0; i < expr.arguments.size(); ++i) {
                const auto* field = constructor_field(*cls, i);
                const auto& arg = *expr.arguments[i];
                if (field && !field->class_name.empty()) {
                    const Expression& source = arg.kind == Expression::Kind::Take && arg.left ? *arg.left : arg;
                    if (source.kind == Expression::Kind::RecordConstruct) {
                        check_constructor(source, field->class_name, state);
                        continue;
                    }
                    if (source.kind == Expression::Kind::Call || source.kind == Expression::Kind::SumAccess) {
                        check_value(source, state, functions);
                        continue;
                    }
                    if (source.kind != Expression::Kind::Variable) reject(arg, "nested return constructor requires named class owner or fresh constructor");
                    auto& owner = local(source, state);
                    if (owner.class_name != field->class_name || owner.mode != Mode::Value || owner.moved ||
                            owner.exclusive_loan || owner.shared_loans || !owner.moved_fields.empty())
                        reject(arg, "nested return constructor requires live unique complete owner");
                    owner.moved = true; continue;
                }
                if (!field || !field->int_array) { check_value(arg, state, functions); continue; }
                const auto& source = arg.kind == Expression::Kind::Take && arg.left ? *arg.left : arg;
                if (source.kind == Expression::Kind::ArrayConstruct) continue;
                if (source.kind != Expression::Kind::Variable)
                    reject(arg, "owning return constructor requires a named lexical array or fresh array");
                auto& owner = local(source, state);
                if (!owner.int_array || owner.mode != Mode::Value || owner.moved || owner.shared_loans || owner.exclusive_loan)
                    reject(arg, "owning return constructor requires a live unique array");
                owner.moved = true;
            }
        };
        auto check_array_effect = [&](const Expression& call, Locals& state) {
            if (!call.left)
                reject(call, "native array mutation requires a named owner");
            array_owner(*call.left, state, true);
            // clear() only resets the length, but it is still a mutation, so the
            // mutable-owner check above applies to it as it does to add and set.
            if (call.name == "clear") {
                if (!call.arguments.empty()) reject(call, "native array clear() takes no arguments");
                return;
            }
            const std::size_t arity = call.name == "add" || call.name == "reserve" ||
                    call.name == array_signatures::kAddCodepoints ? 1 : call.name == "set" ? 2 : 0;
            if (!arity || call.arguments.size() != arity)
                reject(call, "native array effect requires add(value), set(index,value), clear() or reserve(capacity)");
            const auto& argument = *call.arguments.back();
            if (call.name == "add" && argument.kind == Expression::Kind::Take && argument.left &&
                    argument.left->kind == Expression::Kind::Variable) {
                auto& owner = local(*argument.left, state);
                if (!owner.class_name.empty()) {
                    if (owner.mode != Mode::Value || owner.moved || owner.exclusive_loan || owner.shared_loans ||
                            !owner.moved_fields.empty())
                        reject(argument, "ownership violation: array append take! requires a live unique complete nominal owner");
                    owner.moved = true;
                    array_owner(*call.left, state, true);
                    return;
                }
            }
            if (call.name == "add" && argument.kind == Expression::Kind::RecordConstruct &&
                    layouts.requires_owned_result(argument.name)) {
                check_nominal_payload(argument, state, functions);
                // The selected receiver must still be owned after argument evaluation.
                array_owner(*call.left, state, true);
                return;
            }
            for (const auto& arg : call.arguments) check_value(*arg, state, functions);
        };
        ast_names::Names tail_names;
        if (named_loans) ast_names::add_tail_names(function, tail_names);
        const auto live_statements = named_loans
            ? ast_names::live_before(function.statements, tail_names) : std::vector<ast_names::Names>{};
        const auto live_locals = named_loans
            ? ast_names::live_before(function.locals, live_statements.front()) : std::vector<ast_names::Names>{};
        for (const auto& binding : function.locals) {
            if (named_loans)
                end_dead_loans(live_locals[static_cast<std::size_t>(&binding - function.locals.data())], locals);
            LocalOwnership entry;
            entry.heap_owned = binding.heap_owned;
            entry.int_array = binding.int_array;
            entry.native_box_i64 = binding.native_box_i64;
            entry.mutable_owner = binding.owner_mutable;
            entry.assignable = binding.assignable;
            entry.class_name = binding.class_name;
            entry.nominal_sum_owner = !binding.sum_type.empty() &&
                !native_sum(program, binding.sum_type).value_class.empty();
            if (entry.nominal_sum_owner && (binding.assignable || !binding.initializer))
                throw std::runtime_error("nominal sum owner requires a fixed binding and checked initializer");
            if (binding.native_box_i64) {
                if (!binding.heap_owned || binding.assignable || binding.owner_mutable ||
                        binding.new_class || binding.move_class || binding.int_array ||
                        !binding.initializer ||
                        binding.initializer->kind != Expression::Kind::Integer ||
                        function.name != "main" || !function.parameters.empty() ||
                        function.async_source_i64 || !function.source_tasks.empty() ||
                        !function.future_pipelines.empty() ||
                        !function.actor_spawns.empty() || !function.actor_actions.empty() ||
                        !function.ready_await_actor.empty() || !function.done_await_actor.empty())
                    throw std::runtime_error(
                        "ATTO_BOX_MAIN_V1_REJECT: Box<int> ownership context unverified");
            } else if (binding.int_array) {
                if (!binding.owner_mutable || binding.heap_owned)
                    throw std::runtime_error("invalid native Array<int> owner");
                if (binding.initializer) {
                    const Expression& split = *binding.initializer;
                    if (binding.array_element_type != ScalarType::String ||
                            split.kind != Expression::Kind::ArrayCall ||
                            split.name != "split_literal" ||
                            !split.left || split.arguments.size() != 1)
                        throw std::runtime_error(
                            "ownership violation: only String.split_literal may initialize a native owned array");
                    // Verify borrowed inputs before creating a new unique
                    // array owner. The receiver and delimiter stay in the
                    // same invocation String region until the split finishes.
                    check_value(*split.left, locals, functions);
                    check_value(*split.arguments.front(), locals, functions);
                }
            } else if (binding.name.rfind("$effect", 0) == 0 && binding.initializer &&
                    binding.initializer->kind == Expression::Kind::ArrayCall) {
                const auto& call = *binding.initializer;
                check_array_effect(call, locals);
            } else if (!binding.task_await_name.empty()) {
                if (binding.scalar_type != ScalarType::I64 ||
                        binding.initializer)
                    throw std::runtime_error(
                        "ownership violation: invalid Task<int> await result binding");
                const bool task_exists = std::any_of(
                    function.source_tasks.begin(), function.source_tasks.end(),
                    [&](const SourceTaskI64Binding& task) {
                        return task.name == binding.task_await_name &&
                            task.awaited;
                    });
                if (!task_exists)
                    throw std::runtime_error(
                        "ownership violation: Task<int> await lost producer provenance");
                // Capture-free producer transfers no caller owner or borrow.
                // The awaited scalar becomes an ordinary owned stack value.
            } else if (!binding.future_await_name.empty()) {
                if (binding.scalar_type != ScalarType::I64 ||
                        binding.initializer)
                    throw std::runtime_error(
                        "ownership violation: invalid Future<int> await result binding");
                const auto future = std::find_if(
                    function.future_pipelines.begin(),
                    function.future_pipelines.end(),
                    [&](const SourceFuturePipelineI64Binding& pipeline) {
                        return pipeline.name == binding.future_await_name &&
                            pipeline.awaited;
                    });
                if (future == function.future_pipelines.end())
                    throw std::runtime_error(
                        "ownership violation: Future<int> await lost pipeline provenance");
                types::validate_future_pipeline_chain(future->plans);
            } else if (binding.projected_array_loan) {
                const auto& loan = *binding.initializer;
                if (!loan.left || !loan.left->indexed_projection || !loan.left->left ||
                        loan.left->arguments.size() != 1 || loan.left->resolved_class != binding.class_name ||
                        (loan.kind != Expression::Kind::Borrow && loan.kind != Expression::Kind::BorrowMut))
                    reject(loan, "invalid native lexical element loan");
                const auto& projection = *loan.left;
                check_value(*projection.arguments.front(), locals, functions);
                const bool exclusive = loan.kind == Expression::Kind::BorrowMut;
                auto& owner = array_owner(*projection.left, locals, exclusive);
                const std::size_t ticket = take_array_loan(loan, owner, exclusive);
                entry.mode = exclusive ? Mode::BorrowMut : Mode::Borrow;
                entry.incoming_borrow = true;
                entry.element_loan_root = native_place(*projection.left).first;
                entry.element_loan_ticket = ticket;
                entry.mutable_paths = layouts.mutable_paths(binding.class_name);
                entry.subobjects = layouts.at(binding.class_name).subobjects;
                entry.class_fields = class_fields.at(binding.class_name);
                entry.class_array_fields = class_arrays.at(binding.class_name);
                entry.final_fields = class_finals.at(binding.class_name);
                entry.public_fields = layouts.accessible(binding.class_name, function.method_owner);
            } else if (binding.record_view) {
                check_value(*binding.initializer, locals, functions);
                const bool owning = layouts.requires_owned_result(binding.class_name);
                if (binding.explicit_factory_take) {
                    const auto& init = *binding.initializer;
                    if (!owning || init.kind != Expression::Kind::Call)
                        reject(init, "explicit factory take requires an owned class result");
                    const auto called = functions.find(native_function_slot(init.name, init.arguments.size()));
                    if (called == functions.end() || called->second->return_class != binding.class_name)
                        reject(init, "explicit factory take requires matching nominal class result");
                }
                const bool consumed_sum = binding.initializer->kind == Expression::Kind::SumAccess &&
                    !binding.initializer->nominal_sum_payload.empty();
                entry.record_view = !owning && !consumed_sum;
                entry.mode = owning || consumed_sum ? Mode::Value : Mode::Borrow;
                entry.mutable_owner = (owning || consumed_sum) && binding.owner_mutable;
                entry.mutable_paths = layouts.mutable_paths(binding.class_name);
                entry.subobjects = layouts.at(binding.class_name).subobjects;
                entry.class_fields = class_fields.at(binding.class_name);
                entry.class_array_fields = class_arrays.at(binding.class_name);
                entry.final_fields = class_finals.at(binding.class_name);
                entry.public_fields = layouts.accessible(binding.class_name, function.method_owner);
            } else if (binding.new_class) {
                // Pure syntax alone is insufficient: experimental owned-int
                // operands carry fallible region reads. Do not let one unwind
                // an incompletely constructed object before drop glue exists.
                std::function<void(const Expression&)> validate_scalar;
                validate_scalar = [&](const Expression& expr) {
                    using K = Expression::Kind;
                    if (expr.kind == K::Integer || expr.kind == K::Boolean || expr.kind == K::String) return;
                    if (expr.kind == K::SumConstruct) {
                        for (const auto& arg : expr.arguments) validate_scalar(*arg);
                        return;
                    }
                    if (expr.kind == K::Field) {
                        check_value(expr, locals, functions);
                        return;
                    }
                    if (expr.kind == K::Variable) {
                        const auto it = locals.find(expr.name);
                        if (it == locals.end() || it->second.heap_owned ||
                                it->second.int_array || !it->second.class_name.empty())
                            reject(expr, "native scalar constructor arguments require plain stack scalar values");
                        check_value(expr, locals, functions);
                        return;
                    }
                    if ((expr.kind == K::Negate || expr.kind == K::LogicalNot) && expr.left) {
                        validate_scalar(*expr.left); return;
                    }
                    if ((expr.kind == K::Add || expr.kind == K::Subtract ||
                            expr.kind == K::Multiply || expr.kind == K::Equal ||
                            expr.kind == K::NotEqual || expr.kind == K::Less ||
                            expr.kind == K::LessEqual || expr.kind == K::Greater ||
                            expr.kind == K::GreaterEqual || expr.kind == K::LogicalAnd ||
                            expr.kind == K::LogicalOr || expr.kind == K::LogicalXor ||
                            expr.kind == K::BitXor) &&
                            expr.left && expr.right) {
                        validate_scalar(*expr.left);
                        validate_scalar(*expr.right);
                        return;
                    }
                    if (expr.kind == K::Conditional && expr.when_true && expr.when_false &&
                            (expr.condition || (expr.condition_lhs && expr.condition_rhs))) {
                        if (expr.condition) validate_scalar(*expr.condition);
                        if (expr.condition_lhs) validate_scalar(*expr.condition_lhs);
                        if (expr.condition_rhs) validate_scalar(*expr.condition_rhs);
                        validate_scalar(*expr.when_true);
                        validate_scalar(*expr.when_false);
                        return;
                    }
                    reject(expr, "native scalar constructor argument requires pure integer expression");
                };
                const auto cls = std::find_if(program.classes.begin(), program.classes.end(),
                    [&](const ClassDecl& item) { return item.name == binding.class_name; });
                for (std::size_t i = 0; i < binding.constructor_arguments.size(); ++i) {
                    const auto& arg = binding.constructor_arguments[i];
                    const auto* field = constructor_field(*cls, i);
                    if (field && !field->class_name.empty()) {
                        const Expression& source = arg->kind == Expression::Kind::Take && arg->left ? *arg->left : *arg;
                        if (source.kind != Expression::Kind::Variable) reject(*arg, "nested constructor requires a unique named class owner");
                        auto& owner = local(source, locals);
                        if (owner.class_name != field->class_name || owner.mode != Mode::Value || owner.moved ||
                                owner.exclusive_loan || owner.shared_loans || !owner.moved_fields.empty())
                            reject(*arg, "nested constructor requires a live unique complete class owner");
                        owner.moved = true; continue;
                    }
                    if (field && !field->shared_class.empty()) {
                        check_value(*arg, locals, functions);
                        continue;
                    }
                    if (!field || !field->int_array) { validate_scalar(*arg); continue; }
                    const Expression* source = arg.get();
                    if (source->kind == Expression::Kind::Take && source->left) source = source->left.get();
                    if (source->kind != Expression::Kind::Variable)
                        reject(*arg, "collection constructor requires a unique named lexical array");
                    auto& owner = local(*source, locals);
                    if (!owner.int_array || owner.mode != Mode::Value || owner.moved ||
                            owner.exclusive_loan || owner.shared_loans)
                        reject(*arg, "collection constructor requires a live unique array owner");
                    owner.moved = true;
                }
                entry.mutable_paths = layouts.mutable_paths(binding.class_name);
                entry.subobjects = layouts.at(binding.class_name).subobjects;
                entry.class_fields = class_fields.at(binding.class_name);
                entry.class_array_fields = class_arrays.at(binding.class_name);
                entry.final_fields = class_finals.at(binding.class_name);
                entry.public_fields = layouts.accessible(binding.class_name, function.method_owner);
            } else if (binding.move_class) {
                take_class(binding, locals, entry);
            } else if (binding.named_class_loan) {
                start_class_loan(binding, locals, entry);
            } else if (scalar_view(binding)) {
                if (binding.assignable || !binding.inferred_scalar)
                    reject(*binding.initializer, "E_BORROW: field views require a fixed inferred binding");
                check_call(*binding.initializer, locals, functions, &entry);
            } else {
                check_value(*binding.initializer, locals, functions);
            }
            locals.emplace(binding.name, std::move(entry));
        }
        std::vector<const Statement*> deferred_effects;
        // Provenance for an array field is tracked as a single compile-time
        // shadow handle in this first native slice. Branch-specific moves
        // require phi ownership slots, so reject the entire mixed case.
        const bool conditional_effects = std::any_of(function.statements.begin(),
            function.statements.end(), [](const Statement& stmt) {
                return stmt.kind == Statement::Kind::Conditional;
            });
        const bool owning_return = class_arrays.count(function.return_class) &&
            layouts.requires_owned_result(function.return_class);
        // Leaf records snapshot into root storage. Owning aggregates instead
        // move their array owners into a caller-provided region before cleanup.
        std::function<void(const Expression&, Locals&)> check_return;
        check_return = [&](const Expression& expr, Locals& state) {
            if (!function.return_class.empty() && expr.kind == Expression::Kind::Variable) {
                auto& owner = local(expr, state);
                if (owner.moved) reject(expr, "ownership violation: return of moved class '" + expr.name + "'");
                if (owner.class_name != function.return_class || owner.exclusive_loan ||
                        (owner.mode != Mode::Value && (!owner.record_view || owning_return)) || owner.shared_loans ||
                        !owner.moved_fields.empty() || (!owning_return && (!owner.class_array_fields.empty() ||
                        owner.final_fields.size() != owner.class_fields.size())))
                    reject(expr, "E_BORROW: record return requires a live transferable owner or immutable leaf without active loans");
                if (owner.mode == Mode::Value) owner.moved = true;
                return;
            }
            if (!function.return_class.empty() && expr.kind == Expression::Kind::RecordConstruct) {
                check_constructor(expr, function.return_class, state);
                return;
            }
            if (!function.return_class.empty() && expr.kind == Expression::Kind::Conditional) {
                if (expr.condition) check_value(*expr.condition, state, functions);
                else { check_value(*expr.condition_lhs, state, functions); check_value(*expr.condition_rhs, state, functions); }
                Locals yes = state, no = state;
                check_return(*expr.when_true, yes); check_return(*expr.when_false, no);
                if (!same_affine_state(yes, no)) reject(expr, "record return ternary ownership mismatch");
                state = std::move(yes);
                return;
            }
            check_value(expr, state, functions);
        };
        std::vector<Locals> structured_exits;
        std::unordered_set<std::string> root_names;
        for (const auto& item : locals) root_names.insert(item.first);
        std::unordered_map<std::string, unsigned> iteration_loans;
        std::function<void(const Statement&, Locals&)> check_effect;
        std::size_t scalar_loop_depth = 0;
        // Only an arm that reaches the code after the conditional takes part in
        // the join: a return, break or continue was checked on its own edge.
        auto join_arms = [](const Statement& stmt, Locals yes, Locals no, Locals& state) {
            const bool yes_live = falls_through(stmt.then_statements);
            const bool no_live = falls_through(stmt.else_statements);
            if (yes_live && no_live && !join_affine_state(yes, no))
                throw std::runtime_error(
                    "ownership violation: conditional CFG predecessor ownership mismatch at byte " +
                    std::to_string(stmt.offset));
            if (yes_live) state = std::move(yes);
            else if (no_live) state = std::move(no);
        };
        auto scoped_entry = [&](const LocalBinding& binding) {
            LocalOwnership entry;
            entry.int_array = binding.int_array;
            entry.native_box_i64 = binding.native_box_i64;
            entry.mutable_owner = binding.owner_mutable;
            entry.assignable = binding.assignable;
            entry.class_name = binding.class_name;
            if (!binding.class_name.empty() && !binding.move_class) {
                if (!class_fields.count(binding.class_name))
                    throw std::runtime_error("native scoped value has unknown class");
                const bool owning = layouts.requires_owned_result(binding.class_name);
                if (owning && !binding.explicit_factory_take && !binding.projected_array_loan && !binding.array_iteration_loan) {
                    const bool factory = binding.initializer &&
                        (binding.initializer->kind == Expression::Kind::Call ||
                         (binding.initializer->kind == Expression::Kind::SumAccess && !binding.initializer->nominal_sum_payload.empty()));
                    const bool flat_constructor = binding.initializer && class_arrays.at(binding.class_name).empty() &&
                        layouts.at(binding.class_name).subobjects.empty() && binding.initializer->kind == Expression::Kind::RecordConstruct;
                    if (!binding.record_view || (!factory && !flat_constructor))
                        throw std::runtime_error("native scoped owned class requires a typed factory or fresh flat constructor: " +
                            binding.name + " (" + binding.class_name + ") at byte " + std::to_string(binding.offset));
                }
                entry.mode = (owning || binding.explicit_factory_take) ? Mode::Value : Mode::Borrow;
                entry.record_view = !owning && !binding.explicit_factory_take;
                if (binding.array_iteration_loan) {
                    entry.mode = Mode::Borrow;
                    entry.record_view = !owning;
                    entry.mutable_owner = false;
                    entry.incoming_borrow = true;
                }
                if (binding.projected_array_loan) {
                    entry.mode = binding.owner_mutable ? Mode::BorrowMut : Mode::Borrow;
                    entry.record_view = false;
                    entry.incoming_borrow = true; // confined to the lexical element loan
                }
                entry.mutable_paths = layouts.mutable_paths(binding.class_name);
                entry.subobjects = layouts.at(binding.class_name).subobjects;
                entry.class_fields = class_fields.at(binding.class_name);
                entry.class_array_fields = class_arrays.at(binding.class_name);
                entry.final_fields = class_finals.at(binding.class_name);
                entry.public_fields = layouts.accessible(binding.class_name, function.method_owner);
            }
            return entry;
        };
        auto release_element_scope = [&](const std::string& name, Locals& state) {
            auto found = state.find(name);
            if (found != state.end() && !found->second.class_loan_root.empty()) end_loan(name, state);
            if (found == state.end() || found->second.element_loan_root.empty()) return;
            release({found->second.element_loan_root,
                found->second.mode == Mode::BorrowMut, false, found->second.class_name, {},
                found->second.element_loan_ticket}, state);
            found->second.element_loan_root.clear();
        };
        // State at the head of each enclosing loop, innermost last, and the
        // names that its jumps still need.
        std::vector<Locals> loop_entries;
        std::vector<ast_names::JumpNames> loop_jumps;
        // For each enclosing loop, the outer owners as each break leaves them.
        std::vector<std::vector<Locals>> loop_breaks;
        auto scoped_effects = [&](const std::vector<Statement>& body, Locals& state) {
            if (named_loans) {
                const ast_names::Names after = live_after;
                const auto live = ast_names::live_before(body, after,
                    loop_jumps.empty() ? nullptr : &loop_jumps.back());
                for (std::size_t i = 0; i < body.size(); ++i) {
                    end_dead_loans(live[i], state);
                    live_after = live[i + 1];
                    check_effect(body[i], state);
                }
                end_dead_loans(after, state);
                live_after = after;
            } else {
                for (const auto& action : body) check_effect(action, state);
            }
            for (auto action = body.rbegin(); action != body.rend(); ++action) {
                if (action->kind != Statement::Kind::ScopedLocal) continue;
                release_element_scope(action->branch_local->name, state);
                state.erase(action->branch_local->name);
            }
        };
        auto loop_effects = [&](const std::vector<Statement>& body, const Locals& entry, Locals& state,
                                const ast_names::Names& after_loop) {
            loop_entries.push_back(entry);
            loop_jumps.push_back({after_loop, live_after});
            loop_breaks.emplace_back();
            scoped_effects(body, state);
            auto breaks = std::move(loop_breaks.back());
            loop_breaks.pop_back();
            loop_jumps.pop_back();
            loop_entries.pop_back();
            return breaks;
        };
        // What a break moved is moved after the loop.
        auto leave_loop = [](const std::vector<Locals>& breaks, Locals& state) {
            for (const auto& leaving : breaks)
                for (const auto& owner : leaving) {
                    const auto outer = state.find(owner.first);
                    if (outer == state.end()) continue;
                    outer->second.moved |= owner.second.moved;
                    outer->second.moved_fields.insert(
                        owner.second.moved_fields.begin(), owner.second.moved_fields.end());
                }
        };
        check_effect = [&](const Statement& stmt, Locals& state) {
            if (stmt.kind == Statement::Kind::Break ||
                    stmt.kind == Statement::Kind::Continue) {
                if (loop_entries.empty())
                    throw std::runtime_error("ownership violation: break/continue outside a loop");
                // Both edges rejoin code that was checked against the loop's
                // entry state. Owners declared inside the loop are finished on
                // the edge. Everything older must be exactly as it was, except
                // that a break may have moved an owner, as in one arm of a
                // conditional: no iteration follows. After a break, an older
                // loan that is not used again has ended.
                Locals entry = loop_entries.back(), ended = state, leaving;
                ast_names::Names outer_names, open_names;
                for (const auto& outer : entry) {
                    outer_names.insert(outer.first);
                    if (stmt.kind == Statement::Kind::Continue ||
                            loop_jumps.back().after_break.count(outer.first))
                        open_names.insert(outer.first);
                }
                end_dead_loans(open_names, entry);
                end_dead_loans(open_names, ended);
                for (const auto& name : outer_names) {
                    const auto now = ended.find(name);
                    if (now != ended.end()) leaving.emplace(name, now->second);
                }
                const bool leaves = stmt.kind == Statement::Kind::Break;
                Locals joined = entry;
                if (leaves ? !join_affine_state(joined, leaving) : !same_affine_state(entry, leaving))
                    throw std::runtime_error(
                        "ownership violation: break/continue must preserve outer owners and loans" +
                        moved_since(entry, leaving));
                if (leaves) loop_breaks.back().push_back(std::move(leaving));
                return;
            }
            if (stmt.kind == Statement::Kind::Throw) {
                if (stmt.expression) check_value(*stmt.expression, state, functions);
                return; // the process ends here
            }
            // The next iteration can use every name of the loop again.
            ast_names::Names after_loop;
            if (named_loans && ast_names::repeats(stmt)) {
                after_loop = live_after;
                ast_names::add_names(stmt, live_after);
            }
            if (stmt.kind == Statement::Kind::Loop) {
                if (++scalar_loop_depth > 16)
                    throw std::runtime_error("ownership violation: native scalar loop nesting limit");
                struct Depth {
                    std::size_t& n;
                    ~Depth() { --n; }
                } scoped_depth{scalar_loop_depth};
                Locals body = state;
                const auto breaks = loop_effects(stmt.then_statements, state, body, after_loop);
                if (falls_through(stmt.then_statements) && !same_affine_state(state, body))
                    throw std::runtime_error(
                        "ownership violation: scalar loop backedge changes affine ownership/loans" +
                        moved_since(state, body));
                leave_loop(breaks, state);
                return;
            }
            if (stmt.kind == Statement::Kind::ScalarWrite) {
                const auto found = state.find(stmt.receiver);
                if (found == state.end()) throw std::runtime_error("assignment requires a visible scalar slot");
                auto writable = [&]() {
                    const auto& target = state.at(stmt.receiver);
                    return target.assignable && !target.heap_owned && !target.int_array && target.class_name.empty() &&
                        target.shared_loans == 0 && !target.exclusive_loan;
                };
                if (!state.at(stmt.receiver).assignable)
                    throw std::runtime_error("E_IMMUTABLE_REBIND: cannot reassign fixed scalar binding");
                if (!writable()) throw std::runtime_error("assignment requires an unloaned mutable scalar slot");
                check_value(*stmt.expression, state, functions);
                if (!writable()) throw std::runtime_error("assignment cannot publish through an active loan");
                state.at(stmt.receiver).moved = false;
                return;
            }
            if (stmt.kind == Statement::Kind::TelemetryLogInfo) {
                // Source literal and exact checked runtime descriptor are
                // validated by the parser and backend-specific IR admission.
                // This statement reads/moves no guest-owned state.
                if (!stmt.expression && stmt.telemetry_operation.size() > 0 &&
                    stmt.telemetry_operation.size() <= 96) return;
                throw std::runtime_error("unverified native static log.info ownership effect");
            }
            if (stmt.kind == Statement::Kind::UsingTelemetrySpan) {
                // Token is compiler-owned and unrepresentable in Locals.
                // Do not permit a borrowed/moved owner to cross this
                // unverified non-suspending cleanup boundary.
                Locals inside = state;
                scoped_effects(stmt.then_statements, inside);
                end_dead_loans(live_after, state);
                if (!same_affine_state(state, inside))
                    throw std::runtime_error(
                        "native telemetry scope requires unchanged affine ownership at exit");
                return;
            }
            if (stmt.kind == Statement::Kind::Conditional) {
                if (stmt.condition) check_value(*stmt.condition, state, functions);
                else { check_pure_guard(*stmt.condition_lhs, state, functions); check_pure_guard(*stmt.condition_rhs, state, functions); }
                Locals yes = state, no = state;
                scoped_effects(stmt.then_statements, yes); scoped_effects(stmt.else_statements, no);
                join_arms(stmt, std::move(yes), std::move(no), state);
                return;
            }
            if (stmt.kind == Statement::Kind::Return) {
                Locals taken = state;
                if (stmt.expression) {
                    if (!function.return_class.empty() || (!function.return_sum.empty() &&
                            !native_sum(program, function.return_sum).value_class.empty())) {
                        // Transfer only on the terminal edge. The untaken
                        // sibling must retain all of its original owners.
                        check_return(*stmt.expression, taken);
                    } else {
                        check_value(*stmt.expression, taken, functions);
                        // Only this edge leaves with the moves; an owner that
                        // the shared cleanup would release cannot join them.
                        Locals kept = state;
                        if (!join_affine_state(kept, taken))
                            throw std::runtime_error("structured return ownership transfer requires terminal-edge analysis");
                    }
                }
                // Branch-local projection loans end on this terminal edge.
                // Release leaf-most lexical loans first, before removing aliases.
                for (const auto& entry : taken)
                    if (!root_names.count(entry.first)) release_element_scope(entry.first, taken);
                Locals exit;
                for (const auto& name : root_names) exit.emplace(name, taken.at(name));
                for (const auto& loan : iteration_loans) if (exit.count(loan.first)) {
                    if (exit.at(loan.first).shared_loans < loan.second) throw std::runtime_error("internal loop loan accounting");
                    exit.at(loan.first).shared_loans -= loan.second;
                }
                structured_exits.push_back(std::move(exit)); return;
            }
            if (stmt.kind == Statement::Kind::ForIndex) {
                check_value(*stmt.branch_local->initializer, state, functions);
                Locals entrance = state;
                auto iterator = scoped_entry(*stmt.branch_local); iterator.mutable_owner = true;
                if (!entrance.emplace(stmt.branch_local->name, iterator).second)
                    throw std::runtime_error("native index loop shadows live owner");
                Locals body = entrance;
                check_value(*stmt.condition, body, functions);
                if (!same_affine_state(entrance, body)) throw std::runtime_error("index condition must preserve ownership");
                const auto breaks = loop_effects(stmt.then_statements, entrance, body, after_loop);
                // Without a fall-through only `continue` reaches the step, and
                // it was checked to carry the entry state.
                if (!falls_through(stmt.then_statements)) body = entrance;
                check_value(*stmt.loop_step, body, functions);
                if (!same_affine_state(entrance, body))
                    throw std::runtime_error("ownership violation: index back-edge must preserve outer owners and loans" +
                        moved_since(entrance, body));
                leave_loop(breaks, state);
                return;
            }
            if (stmt.kind == Statement::Kind::ForEach) {
                auto& owner = array_owner(*stmt.expression, state, false);
                ++owner.shared_loans;
                const auto& source = *stmt.expression;
                const std::string source_name = native_place(source).first;
                ++iteration_loans[source_name];
                const Locals entrance = state;
                Locals body = entrance;
                const auto& iterator = *stmt.branch_local;
                if (!body.emplace(iterator.name, scoped_entry(iterator)).second)
                    throw std::runtime_error("native for-of element shadows live owner");
                const auto breaks = loop_effects(stmt.then_statements, entrance, body, after_loop);
                body.erase(iterator.name);
                if (falls_through(stmt.then_statements) && !same_affine_state(entrance, body))
                    throw std::runtime_error("ownership violation: for-of back-edge must preserve outer owners and loans" +
                        moved_since(entrance, body));
                // No mutation/move can retire this owner while the read loan is
                // active. Repeated iterations start in the same affine state.
                --owner.shared_loans;
                --iteration_loans[source_name];
                leave_loop(breaks, state);
                return;
            }
            if (stmt.kind == Statement::Kind::ScopedLocal) {
                const LocalBinding& local = *stmt.branch_local;
                if (state.count(local.name))
                    throw std::runtime_error("ownership violation: branch local shadows live owner at byte " +
                        std::to_string(local.offset));
                if (local.named_class_loan) {
                    LocalOwnership entry;
                    start_class_loan(local, state, entry);
                    state.emplace(local.name, std::move(entry));
                    return;
                }
                if (local.move_class) {
                    auto entry = scoped_entry(local);
                    take_class(local, state, entry);
                    if (!entry.class_array_fields.empty())
                        throw std::runtime_error("moving a class that owns arrays into a nested scope requires "
                            "scoped region/drop lowering at byte " + std::to_string(local.offset));
                    state.emplace(local.name, std::move(entry));
                    return;
                }
                if (local.projected_array_loan) {
                    if (!local.initializer || !local.initializer->left ||
                            !local.initializer->left->indexed_projection ||
                            local.initializer->left->resolved_class != local.class_name || local.assignable)
                        throw std::runtime_error("native scoped array element loan requires a checked lexical scope");
                    const auto& projection = *local.initializer->left;
                    if (!projection.left || projection.arguments.size() != 1 ||
                            (local.initializer->kind != Expression::Kind::Borrow &&
                             local.initializer->kind != Expression::Kind::BorrowMut))
                        reject(projection, "invalid scoped array element loan");
                    check_value(*projection.arguments.front(), state, functions);
                    const bool exclusive = local.initializer->kind == Expression::Kind::BorrowMut;
                    auto& owner = array_owner(*projection.left, state, exclusive);
                    const std::size_t ticket = take_array_loan(projection, owner, exclusive);
                    auto entry = scoped_entry(local);
                    entry.element_loan_root = native_place(*projection.left).first;
                    entry.element_loan_ticket = ticket;
                    state.emplace(local.name, std::move(entry));
                    return;
                }
                if (local.explicit_factory_take) {
                    // The factory ABI writes directly into caller-owned
                    // storage; never reinterpret an i64 result.
                    if (local.assignable || !local.record_view || !class_arrays.count(local.class_name) ||
                            !layouts.requires_owned_result(local.class_name) ||
                            !local.initializer || local.initializer->kind != Expression::Kind::Call)
                        throw std::runtime_error("E_ORDERED_OWNER_PROFILE: requires a direct class result");
                    const auto& init = *local.initializer;
                    const auto called = functions.find(native_function_slot(init.name, init.arguments.size()));
                    if (called == functions.end() || called->second->return_class != local.class_name)
                        reject(init, "E_ORDERED_OWNER_PROFILE: matching nominal owned result required");
                    check_value(init, state, functions);
                } else if (local.int_array && local.initializer) {
                    const Expression& split = *local.initializer;
                    if (local.array_element_type != ScalarType::String ||
                            split.kind != Expression::Kind::ArrayCall ||
                            split.name != "split_literal" ||
                            !split.left || split.arguments.size() != 1 ||
                            !local.owner_mutable)
                        throw std::runtime_error(
                            "ownership violation: scoped array initializer must be checked String.split_literal");
                    check_value(*split.left, state, functions);
                    check_value(*split.arguments.front(), state, functions);
                } else if (local.initializer) {
                    check_value(*local.initializer, state, functions);
                }
                state.emplace(local.name, scoped_entry(local));
                return;
            }
            if (stmt.kind == Statement::Kind::ArrayCommitFilled) {
                const auto found = state.find(stmt.receiver);
                if (found == state.end() || found->second.class_name.empty())
                    throw std::runtime_error("ownership violation: filled array commit requires named class owner");
                auto& recv = found->second;
                if (recv.class_array_fields.size() != 4)
                    throw std::runtime_error("ownership violation: filled array commit requires exactly four owned Array<int> fields");
                // This source-reachable intrinsic writes all four array slots.
                // Owning the whole class does not grant access to private slots.
                for (const auto& field : recv.class_array_fields)
                    if (!recv.public_fields.count(field))
                        throw std::runtime_error("ownership violation: private class field '" +
                            recv.class_name + "." + field +
                            "' is not accessible to filled array commit");
                if (recv.mode != Mode::Value || !recv.mutable_owner ||
                        recv.moved || !recv.moved_fields.empty() ||
                        recv.exclusive_loan || recv.shared_loans != 0)
                    throw std::runtime_error("ownership violation: filled array commit requires live exclusive mutable whole class");
                if (conditional_effects)
                    throw std::runtime_error("ownership violation: filled array commit requires straight-line ownership CFG");
                // Evaluate every input as a pure scalar before allocation.
                // Calls, borrows and moves cannot be hidden in length/fills.
                check_pure_guard(*stmt.array_commit_length, state, functions);
                if (stmt.array_commit_values.size() != 4)
                    throw std::runtime_error("invalid compiler-owned filled array commit arity");
                for (const auto& v : stmt.array_commit_values)
                    check_pure_guard(*v, state, functions);
                return;
            }
            if (stmt.kind == Statement::Kind::FieldWrite) {
                auto& recv = checked_field(stmt.receiver, stmt.field, stmt.offset, state);
                if (recv.final_fields.count(stmt.field))
                    throw std::runtime_error("ownership violation: cannot reassign final class field");
                if (recv.class_array_fields.count(stmt.field)) {
                    const Expression& move = *stmt.expression;
                    // A local array, or one stored in the compiler's array
                    // class because it is also passed to calls.
                    const bool held = move.left && move.left->kind == Expression::Kind::Field &&
                        move.left->left && move.left->left->kind == Expression::Kind::Variable &&
                        move.left->resolved_class.empty() && state.count(move.left->left->name) &&
                        state.at(move.left->left->name).class_name == array_signatures::kClass;
                    if (move.kind != Expression::Kind::Take || !move.left ||
                            (move.left->kind != Expression::Kind::Variable && !held))
                        reject(move, "ownership violation: Array<int> field requires direct rt take of lexical owner");
                    if (recv.mode == Mode::Borrow || (recv.mode == Mode::Value && !recv.mutable_owner) ||
                            recv.exclusive_loan || recv.shared_loans != 0)
                        reject(move, "ownership violation: Array<int> destination requires exclusive let mut class");
                    // Both sides of a branch must leave the source in the same
                    // state, which the join after the branch checks.
                    LocalOwnership& src = local(held ? *move.left->left : *move.left, state);
                    if ((!held && !src.int_array) || src.mode != Mode::Value ||
                            (!held && !src.mutable_owner) || src.moved ||
                            src.exclusive_loan || src.shared_loans != 0)
                        reject(move, "ownership violation: Array<int> field transfer requires live unique lexical source");
                    // The old field is released only during the verified
                    // infallible native handle swap; the source becomes dead.
                    src.moved = true;
                    return;
                }
                if (recv.mode == Mode::Borrow)
                    throw std::runtime_error("ownership violation: cannot mutate through shared class borrow");
                if (recv.mode == Mode::Value && !recv.mutable_owner)
                    throw std::runtime_error("ownership violation: class mutation requires let mut owner");
                if (recv.exclusive_loan || recv.shared_loans != 0)
                    throw std::runtime_error("E_BORROW: ownership violation: class field write conflicts with active borrow");
                check_value(*stmt.expression, state, functions);
                recv.moved_fields.erase(stmt.field);
            } else if (stmt.kind == Statement::Kind::Call) {
                const Expression& call = *stmt.expression;
                if (call.kind == Expression::Kind::ArrayCall) {
                    check_array_effect(call, state);
                } else if (call.kind == Expression::Kind::Call) {
                    check_call(call, state, functions);
                } else if (call.kind == Expression::Kind::Console) {
                    check_value(call, state, functions);
                } else if (call.kind == Expression::Kind::SumAccess && (call.name == "expect" || call.name == "unwrap")) {
                    // Discarded panic-on-absent extraction, e.g. `failure.expect("msg");`.
                    check_value(call, state, functions);
                } else {
                    throw std::runtime_error("invalid native call statement");
                }
            } else {
                throw std::runtime_error("ownership violation: unsupported conditional arm effect");
            }
        };
        // Recover the lexical effect ordering from the earlier #501
        // ownership fix, using current main's actor-action inventory. This
        // covers top-level statements and admitted actor sends; it does not
        // establish general CFG, local-initializer or channel ABI lowering.
        validate_actor_send_order(function);
        struct LexicalEffect {
            std::size_t offset;
            const Statement* statement;
            const ActorSend* send;
        };
        std::vector<LexicalEffect> lexical_effects;
        lexical_effects.reserve(function.statements.size() + function.actor_actions.size());
        for (const auto& statement : function.statements)
            lexical_effects.push_back({statement.offset, &statement, nullptr});
        for (const auto& action : function.actor_actions) {
            if (action.kind == ActorAction::Kind::Send) {
                const auto& send = function.actor_sends.at(action.index);
                lexical_effects.push_back({send.offset, nullptr, &send});
            }
        }
        // No-send functions retain their existing statement traversal,
        // including any compiler-synthesized statements with equal offsets.
        if (!function.actor_sends.empty()) {
            std::stable_sort(lexical_effects.begin(), lexical_effects.end(),
                [](const LexicalEffect& left, const LexicalEffect& right) {
                    return left.offset < right.offset;
                });
        }
        for (std::size_t i = 1; i < lexical_effects.size(); ++i) {
            const auto& prev = lexical_effects[i - 1];
            const auto& next = lexical_effects[i];
            if (prev.offset == next.offset && (prev.send || next.send))
                throw std::runtime_error("ownership violation: ambiguous actor send source order");
        }
        std::size_t next_statement = 0;
        for (const auto& effect : lexical_effects) {
            if (!effect.send && named_loans && !loans_last_for_scope) {
                end_dead_loans(live_statements[next_statement], locals);
                live_after = live_statements[++next_statement];
            }
            if (effect.send) {
                check_value(*effect.send->payload, locals, functions);
                continue;
            }
            const auto& stmt = *effect.statement;
            if (stmt.kind == Statement::Kind::Defer) {
                if (!structured_exits.empty()) throw std::runtime_error("defer after structured return requires path-specific registration");
                deferred_effects.push_back(&stmt);
                continue;
            }
            if (stmt.kind == Statement::Kind::Conditional) {
                // The bool condition executes once before the branch. Its
                // ownership state is therefore common to both predecessors.
                if (stmt.condition)
                    check_value(*stmt.condition, locals, functions);
                else {
                    check_pure_guard(*stmt.condition_lhs, locals, functions);
                    check_pure_guard(*stmt.condition_rhs, locals, functions);
                }
                Locals then_state = locals;
                Locals else_state = locals;
                scoped_effects(stmt.then_statements, then_state);
                scoped_effects(stmt.else_statements, else_state);
                // Scoped i64 locals have complete lexical lifetime in their
                // own arm; they may not influence the predecessor join or
                // be observable on later exit cleanup paths.
                for (const auto& arm : stmt.then_statements)
                    if (arm.kind == Statement::Kind::ScopedLocal)
                        then_state.erase(arm.branch_local->name);
                for (const auto& arm : stmt.else_statements)
                    if (arm.kind == Statement::Kind::ScopedLocal)
                        else_state.erase(arm.branch_local->name);
                join_arms(stmt, std::move(then_state), std::move(else_state), locals);
                continue;
            }
            check_effect(stmt, locals);
            if (stmt.kind == Statement::Kind::ScopedLocal)
                root_names.insert(stmt.branch_local->name);
        }

        auto check_deferred_exit = [&](Locals& path) {
            for (auto it = deferred_effects.rbegin(); it != deferred_effects.rend(); ++it) {
                const Statement& cleanup = **it;
                if (cleanup.receiver.empty()) {
                    check_call(*cleanup.expression, path, functions);
                    continue;
                }
                auto& recv = checked_field(cleanup.receiver, cleanup.field,
                                           cleanup.offset, path);
                if (recv.final_fields.count(cleanup.field))
                    throw std::runtime_error("ownership violation: cannot reassign final class field");
                if (recv.class_array_fields.count(cleanup.field))
                    throw std::runtime_error("ownership violation: cannot reassign owned Array<int> class field");
                if (recv.mode == Mode::Borrow)
                    throw std::runtime_error("ownership violation: cannot mutate through shared class borrow");
                if (recv.mode == Mode::Value && !recv.mutable_owner)
                    throw std::runtime_error("ownership violation: class mutation requires let mut owner");
                if (recv.exclusive_loan || recv.shared_loans != 0)
                    throw std::runtime_error("E_BORROW: ownership violation: class field write conflicts with active borrow");
                if (function.caught_throw_value)
                    check_caught_throw_scalar_read(*cleanup.expression, path, functions);
                else
                    check_value(*cleanup.expression, path, functions);
                recv.moved_fields.erase(cleanup.field);
            }
        };
        if (function.caught_throw_value) {
            // Type-check payload before unwind; each scoped field cleanup
            // is verified at its LIFO execution point.
            check_caught_throw_scalar_read(*function.caught_throw_value, locals, functions);
            for (auto it = function.caught_throw_defers.rbegin();
                 it != function.caught_throw_defers.rend(); ++it) {
                const auto& effect = *it;
                auto& recv = checked_field(effect.receiver, effect.field,
                                           effect.offset, locals);
                if (recv.final_fields.count(effect.field))
                    throw std::runtime_error("ownership violation: cannot reassign final class field");
                if (recv.class_array_fields.count(effect.field))
                    throw std::runtime_error("ownership violation: cannot reassign owned Array<int> class field");
                if (recv.mode == Mode::Borrow || (recv.mode == Mode::Value && !recv.mutable_owner))
                    throw std::runtime_error("ownership violation: caught throw defer requires mutable receiver");
                if (recv.exclusive_loan || recv.shared_loans)
                    throw std::runtime_error("ownership violation: caught throw defer conflicts with active borrow");
                check_caught_throw_scalar_read(*effect.expression, locals, functions);
                recv.moved_fields.erase(effect.field);
            }
            if (!locals.emplace(function.catch_binding, LocalOwnership{}).second)
                throw std::runtime_error("native caught throw binding shadows live local");
        }
        end_dead_loans(tail_names, locals);
        const Locals cfg_entry = locals;
        // Analyze each taken return independently. Even an explicit scalar
        // rt take in one return branch does not move that value in the
        // fallthrough path, which has a different live ownership state.
        for (const auto& guard : function.early_returns) {
            if (guard.condition)
                check_value(*guard.condition, locals, functions);
            else {
                check_pure_guard(*guard.lhs, locals, functions);
                check_pure_guard(*guard.rhs, locals, functions);
            }
            Locals taken = locals;
            check_return(*guard.result, taken);
            check_deferred_exit(taken);
        }
        if (function.result) {
            if (function.caught_throw_value)
                check_caught_throw_scalar_read(*function.result, locals, functions);
            else
                check_return(*function.result, locals);
        }
        for (auto& exit : structured_exits) check_deferred_exit(exit);
        check_deferred_exit(locals);
        // Build the real guarded-return edge graph and run the reusable
        // field-sensitive fixed-point verifier. This currently models the
        // admitted return-only source CFG. The lattice also handles general
        // diamonds and loops (tested separately), but does not admit new
        // branch-local constructors, exceptional edges or suspension yet.
        ownership::Graph cfg;
        for (const auto& item : cfg_entry) {
            const auto& name = item.first;
            const auto& owner = item.second;
            ownership::PlaceState state;
            state.possible = owner.moved ? ownership::kMoved : ownership::kOwned;
            state.shared_loans = static_cast<unsigned>(owner.shared_loans);
            state.exclusive_loan = owner.exclusive_loan;
            if (owner.class_name.empty()) {
                cfg.entry.emplace(name, state);
            } else {
                // A fieldless nominal object still owns identity/liveness.
                // Track an unspellable proof slot so whole-object reads and
                // moves retain the same CFG checks as nonempty classes.
                if (owner.class_fields.empty())
                    cfg.entry.emplace(name + ".$identity", state);
                for (const auto& field : owner.class_fields) {
                    if (owner.subobjects.count(field)) continue;
                    auto field_state = state;
                    if (owner.moved_fields.count(field))
                        field_state.possible = ownership::kMoved;
                    cfg.entry.emplace(name + "." + field, field_state);
                }
            }
        }
        std::uint64_t entry_loan_id = 1;
        for (auto& item : cfg.entry) {
            auto& state = item.second;
            for (unsigned k = 0; k < state.shared_loans; ++k)
                state.shared_loan_ids.insert(entry_loan_id++);
            if (state.exclusive_loan) state.exclusive_loan_id = entry_loan_id++;
        }
        using OpKind = ownership::Operation::Kind;
        using Ops = std::vector<ownership::Operation>;
        std::function<void(const Expression&, Ops&)> add_effects;
        add_effects = [&](const Expression& expr, Ops& operations) {
            if (expr.kind == Expression::Kind::Variable) {
                const auto found = cfg_entry.find(expr.name);
                const bool object = found != cfg_entry.end() && !found->second.class_name.empty();
                operations.push_back({object ? OpKind::ReadObject : OpKind::Read, expr.name});
                return;
            }
            if (expr.kind == Expression::Kind::ArrayCall) {
                if (expr.name == "to_string" || expr.name == "contains_literal" || expr.name == "starts_with" ||
                        expr.name == "replace_literal")
                    add_effects(*expr.left, operations);
                else
                    operations.push_back({OpKind::Read, native_place_key(*expr.left)});
                for (const auto& arg : expr.arguments)
                    add_effects(*arg, operations);
                return;
            }
            if (expr.kind == Expression::Kind::Field) {
                if ((expr.array_element_field_read && expr.left && expr.left->indexed_projection) ||
                    (expr.temporary_record_field_read && expr.left && expr.left->kind == Expression::Kind::Call)) {
                    add_effects(*expr.left, operations);
                    return;
                }
                if (potential_string_length(expr, cfg_entry)) {
                    add_effects(*expr.left, operations); return;
                }
                if (expr.left && expr.left->kind == Expression::Kind::Field && expr.name == "size") {
                    operations.push_back({OpKind::Read, native_place_key(*expr.left)}); return;
                }
                const auto place = native_place(expr);
                const auto owner = cfg_entry.find(place.first);
                if (owner != cfg_entry.end() && owner->second.int_array) operations.push_back({OpKind::Read, place.first});
                else operations.push_back({owner != cfg_entry.end() && owner->second.subobjects.count(place.second)
                    ? OpKind::ReadObject : OpKind::Read, native_place_key(expr)});
                return;
            }
            if (expr.kind == Expression::Kind::Take && expr.left) {
                if (expr.left->kind == Expression::Kind::Variable) {
                    const auto owner = cfg_entry.find(expr.left->name);
                    operations.push_back({owner != cfg_entry.end() && !owner->second.class_name.empty()
                        ? OpKind::MoveObject : OpKind::Move, expr.left->name});
                    return;
                }
                if (expr.left->kind == Expression::Kind::Field) {
                    if (!expr.left->left ||
                            expr.left->left->kind != Expression::Kind::Variable)
                        reject(expr, "native CFG requires named class field take");
                    operations.push_back({OpKind::Move,
                        expr.left->left->name + "." + expr.left->name});
                    return;
                }
            }
            if (expr.left) add_effects(*expr.left, operations);
            if (expr.right) add_effects(*expr.right, operations);
            if (expr.condition) add_effects(*expr.condition, operations);
            if (expr.condition_lhs) add_effects(*expr.condition_lhs, operations);
            if (expr.condition_rhs) add_effects(*expr.condition_rhs, operations);
            if (expr.when_true) add_effects(*expr.when_true, operations);
            if (expr.when_false) add_effects(*expr.when_false, operations);
            for (const auto& argument : expr.arguments)
                add_effects(*argument, operations);
        };
        auto add_cleanup_effects = [&](const Statement& cleanup, Ops& operations) {
            if (!cleanup.receiver.empty())
                operations.push_back({OpKind::Read, cleanup.receiver + "." + cleanup.field});
            add_effects(*cleanup.expression, operations);
        };
        std::function<void(const Expression&, Ops&)> add_constructor_effects;
        add_constructor_effects = [&](const Expression& expr, Ops& operations) {
            const auto cls = std::find_if(program.classes.begin(), program.classes.end(),
                [&](const ClassDecl& c) { return c.name == expr.name; });
            for (std::size_t i = 0; i < expr.arguments.size(); ++i) {
                const auto* field = constructor_field(*cls, i);
                const auto& arg = *expr.arguments[i];
                const auto& source = arg.kind == Expression::Kind::Take ? *arg.left : arg;
                if (field && !field->class_name.empty()) {
                    if (source.kind == Expression::Kind::RecordConstruct)
                        add_constructor_effects(source, operations);
                    else if (source.kind == Expression::Kind::Call || source.kind == Expression::Kind::SumAccess)
                        add_effects(source, operations);
                    else operations.push_back({OpKind::MoveObject, source.name});
                } else if (field && field->int_array) {
                    if (source.kind != Expression::Kind::ArrayConstruct)
                        operations.push_back({OpKind::Move, source.name});
                } else add_effects(arg, operations);
            }
        };
        auto add_return_effects = [&](const Expression& expr, Ops& operations) {
            if (!function.return_class.empty() && expr.kind == Expression::Kind::Variable &&
                    cfg_entry.at(expr.name).mode == Mode::Value)
                operations.push_back({OpKind::MoveObject, expr.name});
            else if (!function.return_class.empty() && expr.kind == Expression::Kind::RecordConstruct)
                add_constructor_effects(expr, operations);
            else add_effects(expr, operations);
        };
        const std::size_t guard_count = function.early_returns.size();
        cfg.blocks.resize(guard_count * 2 + 1);
        // Record returns can move an owner in either lazy arm. Preserve those
        // terminal edges instead of flattening both arms into sequential reads.
        std::function<void(const Expression*, std::size_t)> append_return_path;
        append_return_path = [&](const Expression* expr, std::size_t block) {
            if (expr && !function.return_class.empty() && expr->kind == Expression::Kind::Conditional) {
                if (expr->condition) add_effects(*expr->condition, cfg.blocks[block].operations);
                else {
                    add_effects(*expr->condition_lhs, cfg.blocks[block].operations);
                    add_effects(*expr->condition_rhs, cfg.blocks[block].operations);
                }
                const std::size_t yes = cfg.blocks.size(), no = yes + 1;
                cfg.blocks.resize(no + 1);
                cfg.blocks[block].successors = {yes, no};
                append_return_path(expr->when_true.get(), yes);
                append_return_path(expr->when_false.get(), no);
                return;
            }
            if (expr) add_return_effects(*expr, cfg.blocks[block].operations);
            for (auto it = deferred_effects.rbegin(); it != deferred_effects.rend(); ++it)
                add_cleanup_effects(**it, cfg.blocks[block].operations);
        };
        for (std::size_t i = 0; i < guard_count; ++i) {
            const auto& guard = function.early_returns[i];
            auto& condition = cfg.blocks[2 * i];
            if (guard.condition) {
                add_effects(*guard.condition, condition.operations);
            } else {
                add_effects(*guard.lhs, condition.operations);
                add_effects(*guard.rhs, condition.operations);
            }
            condition.successors = {2 * i + 1, 2 * i + 2};
            append_return_path(guard.result.get(), 2 * i + 1);
        }
        append_return_path(function.result.get(), guard_count * 2);
        // Every reachable terminal CFG path must end with an explicit
        // conditional drop of the experimental heap-owned places. The
        // emitter backs each DropIfOwned with a runtime live flag; scalar
        // stack locals and trivially destructible class fields need none.
        for (auto& block : cfg.blocks) {
            if (!block.successors.empty()) continue;
            for (const auto& entry : cfg.entry) {
                for (const auto id : entry.second.shared_loan_ids)
                    block.operations.push_back({OpKind::ReleaseShared, entry.first, id});
                if (entry.second.exclusive_loan_id)
                    block.operations.push_back({OpKind::ReleaseExclusive, entry.first, *entry.second.exclusive_loan_id});
            }
            for (const auto& entry : cfg_entry)
                if (entry.second.heap_owned)
                    block.operations.push_back({OpKind::DropIfOwned, entry.first});
        }
        ownership::verify(cfg);

    }
    if (check_order_observer) check_order_observer->functions_done = true;

    // Publication is compilation-unit atomic. First validate every ownership
    // admission without mutating any pipeline authority. Only after all chains
    // succeed do we mark them executable for LLVM lowering.
    for (const auto& function : program.functions) {
        for (const auto& pipeline : function.future_pipelines) {
            std::vector<types::FuturePipelineOwnershipAdmission> admissions;
            admissions.reserve(pipeline.plans.size());
            for (const auto& plan : pipeline.plans) {
                types::FuturePipelineOwnershipAdmission admission;
                admission.declaration_identity = plan.declaration_identity;
                admission.pipeline_node_identity = plan.pipeline_node_identity;
                admission.input_ownership = plan.input_ownership;
                admission.admitted = true;
                admissions.push_back(admission);
            }
            if (!types::publish_future_pipeline_chain(
                    pipeline.plans, admissions).has_value())
                throw std::runtime_error(
                    "ownership violation: Future pipeline proof publication "
                    "failed closed");
        }
    }
    for (auto& function : program.functions)
        for (auto& pipeline : function.future_pipelines) {
            pipeline.ownership_authority_fingerprint =
                future_pipeline_authority_fingerprint(pipeline);
            pipeline.ownership_admitted = true;
        }
}

} // namespace oreslang
