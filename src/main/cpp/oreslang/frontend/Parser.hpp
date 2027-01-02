#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>
#include "oreslang/types/PointerIntHIR.hpp"
#include "oreslang/types/FunctionEffects.hpp"
#include "oreslang/types/FuturePipelineContract.hpp"
#include "oreslang/types/NativeHasFutureContract.hpp"

namespace oreslang {
bool has_direct_pair_formal(std::string_view source);
std::string emit_direct_pair_module(std::string_view source);

// Deliberately restricted native scalar expression AST. The source type system
// distinguishes int and bool even though the initial same-module ABI canonicalizes
// both into i64 slots/results; bool values are always normalized to 0 or 1.
enum class ScalarType { I64, Bool, String };

// No coverage counter: the value of every site field outside a coverage build.
inline constexpr std::uint32_t kNoCoverageSite = UINT32_MAX;

// Sum payloads are values, never untyped integer handles or class pointers.
struct NativeSumType {
    enum class Kind { Option, Result };
    Kind kind = Kind::Option;
    std::string name;
    ScalarType value_type = ScalarType::I64;
    ScalarType error_type = ScalarType::I64;
    // Result<_, Error>: the error slot holds a sanitized trap message and is
    // minted only by `trap` (spec ch. 7); source cannot construct or read it.
    bool trap_error = false;
    std::string value_class{}; // exact nominal success payload; no implicit i64 coercion
    // Exact Option/Result success payload, one level deep and scalar only. It is
    // stored as the inner value's checked record handle.
    std::string value_sum{};
};

struct GenericTypeArgument {
    std::string name; // empty for positional arguments
    std::string type; // native stage 1 admits only int
    bool infer = false;
};
struct GenericParameter {
    std::string name;
    std::string default_type; // empty when required, int or earlier slot otherwise
};

inline constexpr const char* kMixedCaret =
    "mixed operands are not allowed: operator '^^' takes two bools (exclusive or) or two ints (bitwise XOR)";
inline constexpr const char* kIntegerOnlyXor =
    "bool operands are not allowed: '^^=' and Integer.bit_xor are integer XOR; use the '^^' or 'xor' operator";

struct Expression {
    enum class Kind {
        Integer, Boolean, String, Console, Variable,
        Negate, Abs, LogicalNot,
        Add, Subtract, Multiply, Remainder, Modulo, BitAnd, BitXor, BitOr,
        Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual,
        LogicalAnd, LogicalOr, LogicalXor,
        Conditional, Cast, ClosedRecur,
        Call, ArrayCall, ArrayConstruct, RecordConstruct, SumConstruct, SumAccess, Copy, DeepCopy, Take, Share, Borrow, BorrowMut, Field,
        ShiftLeft, ShiftRight, ShiftUnsignedRight, Divide, DivideQuantity, CheckedI32, CheckRefinement,
        // `try { return left; } catch (e) { return right; }` for checked int overflow.
        // It is the whole result of a function, never an operand.
        OverflowCatch
    };
    Kind kind;
    std::size_t offset = 0;
    std::size_t member_offset = 0; // Field and ArrayCall: where the member name starts
    std::int64_t integer = 0;
    bool boolean = false;
    // BitXor written as infix `^^`: two bools or two ints. `^^=` and
    // Integer.bit_xor leave this false and stay integer-only.
    bool infix_caret = false;
    // Minted ONLY by the parser for a compiler-owned Box<int>.get() call.
    // The raw Box owner is non-Copy and must never lower as an i64 value.
    bool native_box_read = false;
    // Source-only unresolved name-bearing argument. Pair-aware binding must
    // prove the effective key/type before any native scalar emission.
    bool named_pun = false;
    // Source identity comparison, checked independently of value equality.
    bool identity_comparison = false;
    bool array_literal = false; // canonical Array.of expression
    bool indexed_projection = false; // source Array[index] syntax
    mutable bool temporary_class_loan = false; // fresh typed class result under call-scoped read loan
    mutable bool native_array_loan = false; // checked lexical call array loan
    mutable bool consumed_class_argument = false; // checked explicit nominal transfer to a call
    // take! into a mut or rebind formal that only uses the value. The callee
    // gets the address; the caller's slot stays responsible for the release.
    mutable bool moved_class_argument = false;
    mutable bool temporary_record_field_read = false; // scalar read of immutable record result
    mutable bool array_element_field_read = false; // checked scalar projection from element
    mutable bool array_element_loan = false; // checked call-scoped element projection
    mutable bool owned_array_element = false; // fresh typed owning construction in Array.add
    mutable bool string_length_access = false; // published by nominal type validation

    mutable ScalarType resolved_type = ScalarType::I64;
    ScalarType cast_target = ScalarType::I64; // checked, identity-only native scalar cast
    mutable std::string resolved_class;
    std::string name;
    // Preserve source receiver through native endpoint admission, before lowering.
    std::string console_receiver;
    enum class ConsoleTarget { Stdout, Stderr, Metadata };
    ConsoleTarget console_target = ConsoleTarget::Stdout;
    // Checked scalar types of the remaining variadic operands, in lexical order.
    mutable std::vector<ScalarType> console_argument_types;
    std::unique_ptr<Expression> left;
    std::unique_ptr<Expression> right;
    // Conditional is the native scalar form of Oreslang's lazy `? :`.
    // condition is a first-class bool expression. condition_lhs/condition_rhs
    // remain only as compatibility fields for the immediately preceding
    // equality-only ternary branch while stacked PRs are reviewed.
    std::unique_ptr<Expression> condition;
    std::unique_ptr<Expression> condition_lhs;
    std::unique_ptr<Expression> condition_rhs;
    std::unique_ptr<Expression> when_true;
    std::unique_ptr<Expression> when_false;
    std::vector<std::unique_ptr<Expression>> arguments;
    std::vector<std::string> argument_names; // indexed in lexical source order
    bool struct_literal = false; // RecordConstruct written `Point{x: 1, y: 2}`; see StructLiterals.hpp
    std::vector<GenericTypeArgument> type_arguments;
    bool type_arguments_present = false;
    mutable std::string sum_type;
    mutable std::string nominal_sum_payload; // resolver-verified affine success class
    // Records a compiler-produced caller-side trap; never collapse this to
    // an ordinary Some constructor without independently proving its operand.
    bool trap_origin = false;
    // A Call produced by an eager `|>` stage (java CallOrigin.VALUE_PIPE_ARGUMENT):
    // arguments[0] is the piped value. Pipeline edges have their own depth budget.
    bool pipeline_stage = false;
    // Private lexical scalar-loop plan. Ordinary visitors must not resolve
    // these state names against the surrounding callable's ownership scope.
    std::vector<std::string> recur_names;
    std::vector<std::unique_ptr<Expression>> recur_initializers;
    std::vector<std::unique_ptr<Expression>> recur_predicates;
    std::vector<std::unique_ptr<Expression>> recur_results;
    std::vector<std::unique_ptr<Expression>> recur_updates;
};

// Independent structural and typed check, replayed at parser validation,
// ownership admission and LLVM lowering. No call, external capture, owned
// value, nested state loop or runtime effect can enter the closed operands.
inline std::optional<ScalarType> closed_recur_operand(
        const Expression& e, const std::vector<std::string>& scope, unsigned depth = 0) {
    using K = Expression::Kind;
    if (depth > 32 || e.native_box_read || e.named_pun || e.identity_comparison || !e.resolved_class.empty() ||
        !e.sum_type.empty() || !e.arguments.empty() || !e.argument_names.empty() ||
        !e.type_arguments.empty() || e.type_arguments_present || e.trap_origin ||
        e.pipeline_stage || e.condition || e.condition_lhs || e.condition_rhs ||
        e.when_true || e.when_false || !e.recur_names.empty() ||
        !e.recur_initializers.empty() || !e.recur_predicates.empty() ||
        !e.recur_results.empty() || !e.recur_updates.empty()) return std::nullopt;
    if (e.kind == K::Integer || e.kind == K::Boolean)
        return !e.left && !e.right && e.name.empty()
            ? std::optional<ScalarType>(e.kind == K::Integer ? ScalarType::I64 : ScalarType::Bool)
            : std::nullopt;
    if (e.kind == K::Variable)
        return !e.left && !e.right && std::find(scope.begin(), scope.end(), e.name) != scope.end()
            ? std::optional<ScalarType>(ScalarType::I64) : std::nullopt;
    if (!e.name.empty() || !e.left) return std::nullopt;
    const auto lhs = closed_recur_operand(*e.left, scope, depth + 1);
    if (e.kind == K::Negate)
        return !e.right && lhs == ScalarType::I64 ? lhs : std::nullopt;
    if (!e.right || lhs != ScalarType::I64 ||
        closed_recur_operand(*e.right, scope, depth + 1) != ScalarType::I64) return std::nullopt;
    switch (e.kind) {
        case K::Add: case K::Subtract: case K::Multiply: return ScalarType::I64;
        case K::Equal: case K::NotEqual: case K::Less: case K::LessEqual:
        case K::Greater: case K::GreaterEqual: return ScalarType::Bool;
        default: return std::nullopt;
    }
}
inline bool valid_closed_recur(const Expression& e) {
    if (e.kind != Expression::Kind::ClosedRecur || e.recur_names.empty() ||
        e.recur_names.size() > 8 || e.recur_initializers.size() != e.recur_names.size() ||
        e.recur_updates.size() != e.recur_names.size() || e.recur_predicates.empty() ||
        e.recur_predicates.size() > 32 || e.recur_results.size() != e.recur_predicates.size() ||
        e.left || e.right || e.condition || e.condition_lhs || e.condition_rhs ||
        e.when_true || e.when_false || !e.arguments.empty() || !e.argument_names.empty() ||
        !e.name.empty() || e.native_box_read || !e.resolved_class.empty() || !e.sum_type.empty() ||
        !e.type_arguments.empty() || e.type_arguments_present || e.trap_origin || e.pipeline_stage) return false;
    std::vector<std::string> scope;
    for (std::size_t i = 0; i < e.recur_names.size(); ++i) {
        const auto& name = e.recur_names[i];
        if (name.empty() || std::find(scope.begin(), scope.end(), name) != scope.end() ||
            !e.recur_initializers[i] ||
            closed_recur_operand(*e.recur_initializers[i], scope) != ScalarType::I64) return false;
        scope.push_back(name);
    }
    for (std::size_t i = 0; i < e.recur_predicates.size(); ++i)
        if (!e.recur_predicates[i] || !e.recur_results[i] ||
            closed_recur_operand(*e.recur_predicates[i], scope) != ScalarType::Bool ||
            closed_recur_operand(*e.recur_results[i], scope) != ScalarType::I64) return false;
    for (const auto& update : e.recur_updates)
        if (!update || closed_recur_operand(*update, scope) != ScalarType::I64) return false;
    return true;
}

// Phase-one native trap supports only total integer-expression structure.
// Arithmetic overflow remains a terminal panic. This predicate deliberately
// rejects calls, variables, dereferences, nested sums, host/actor effects,
// suspension and all non-integer values until effect and cleanup IR is proven.
inline bool native_trap_pure_integer(const Expression& e, std::size_t depth = 0) {
    if (depth > 64) return false;
    switch (e.kind) {
        case Expression::Kind::Integer: return true;
        case Expression::Kind::Negate:
            return e.left && native_trap_pure_integer(*e.left, depth + 1);
        case Expression::Kind::Add:
        case Expression::Kind::Subtract:
        case Expression::Kind::Multiply:
        case Expression::Kind::Remainder:
        case Expression::Kind::Modulo:
            return e.left && e.right &&
                native_trap_pure_integer(*e.left, depth + 1) &&
                native_trap_pure_integer(*e.right, depth + 1);
        default: return false;
    }
}

 // Called only after the closed-expression admission predicate has succeeded.
 // Keep restricted runtime profiles fail-closed rather than introducing a
 // new terminal trap admission or claiming recoverable cleanup.
inline bool native_trap_contains_remainder(const Expression& e) {
    if (e.kind == Expression::Kind::Remainder || e.kind == Expression::Kind::Modulo)
        return true;
    return (e.left && native_trap_contains_remainder(*e.left)) ||
           (e.right && native_trap_contains_remainder(*e.right));
}

// Dynamic recovery remains a named rem/mod expression profile. The separate
// closed predicate is still used by callers requiring constant expressions.
// Type and ownership passes must independently validate every scalar read.
inline bool native_trap_plain_scalar_tree(const Expression& e, std::size_t depth = 0) {
    using K = Expression::Kind;
    if (depth > 64 || e.native_box_read || !e.resolved_class.empty() ||
        !e.sum_type.empty() || e.trap_origin || e.pipeline_stage ||
        !e.arguments.empty() || !e.argument_names.empty() ||
        !e.type_arguments.empty() || e.type_arguments_present ||
        e.condition || e.condition_lhs || e.condition_rhs ||
        e.when_true || e.when_false || !e.recur_names.empty() ||
        !e.recur_initializers.empty() || !e.recur_predicates.empty() ||
        !e.recur_results.empty() || !e.recur_updates.empty()) return false;
    switch (e.kind) {
        case K::Integer:
        case K::Variable:
            return !e.left && !e.right;
        case K::Negate:
            return e.left && !e.right && native_trap_plain_scalar_tree(*e.left, depth + 1);
        case K::Add: case K::Subtract: case K::Multiply:
        case K::Remainder: case K::Modulo:
            return e.left && e.right &&
                native_trap_plain_scalar_tree(*e.left, depth + 1) &&
                native_trap_plain_scalar_tree(*e.right, depth + 1);
        default: return false;
    }
}
inline bool native_trap_recoverable_integer(const Expression& e) {
    return native_trap_pure_integer(e) ||
        (native_trap_plain_scalar_tree(e) && native_trap_contains_remainder(e));
}


// Compile-time readonly structural projection metadata. The parser and
// lowering must explicitly resolve/admit this before it can affect the ABI.
struct StructuralField {
    std::string name;
    ScalarType scalar_type = ScalarType::I64;
};

struct Parameter {
    enum class Mode { Value, Borrow, BorrowMut };
    std::string name;
    std::string class_name; // empty means scalar int/bool
    std::string generic_type; // stage-one i64 generic slot
    std::string pending_type_alias;
    ScalarType scalar_type = ScalarType::I64;
    Mode mode = Mode::Value;
    std::string sum_type;
    // Append to preserve the existing positional aggregate member order.
    std::string structural_contract{};
    std::vector<StructuralField> structural_fields{};
    // ABI placement and binding reassignment are independent of loan mode.
    enum class Passing { Automatic, Direct };
    Passing passing = Passing::Automatic;
    bool rebindable = false;
    std::string shared_class{}; // frozen nominal payload, opaque handle ABI
    bool takes_owner = false; // the callee owns the value: take!, or a receiving formal whose body keeps it
    // mut, rebind: a call may lend, or transfer with take! (atto-spec decision
    // 2026-12-31-ownership-operators-call-site-only).
    bool receives_owner = false;
    bool writes_referent = false; // the formal was spelled with mut
    bool int_array = false; // checked Array<T> formal loan
    ScalarType array_element_type = ScalarType::I64;
    std::string array_record_class{};
    // A method that does not spell its receiver. The body decides whether it
    // writes to the object (atto-spec decision 2026-12-31-method-receivers-and-field-writes).
    bool implicit_receiver = false;
};

// `borrow! x` lends what the formal declares: a write loan to a `mut` one.
inline bool lends_for_writing(const Expression& argument, const Parameter& formal) {
    return formal.mode == Parameter::Mode::BorrowMut && argument.kind == Expression::Kind::Borrow &&
        (!formal.class_name.empty() || formal.int_array);
}

// Immutable, lexical i64 slot with initializer-before-publication semantics.
struct LocalBinding {
    std::string name;
    std::unique_ptr<Expression> initializer;
    bool heap_owned = false;
    bool native_box_i64 = false; // non-Copy Box<int> backed by native owned region
    bool int_array = false; // non-Copy owned i64-slot array local, no escape
    ScalarType array_element_type = ScalarType::I64; // int value or checked immutable String handle
    std::string array_record_class;
    bool array_iteration_loan = false; // readonly class element from an active for-of loan
    bool projected_array_loan = false; // lexical checked element projection
    // `val v = borrow! c`: another name for the class c. It has no storage of
    // its own and ends after its last use.
    bool named_class_loan = false;
    bool record_view = false; // class-valued initializer: leaf view or uniquely owned array-containing call result
    std::string class_name; // only stack-constructed, bounded multi-field i64 class
    bool new_class = false;
    bool constructor_filled = false; // the constructor's own `$fill` call follows
    // Pure scalar constructor arguments, evaluated once at call site.
    std::vector<std::unique_ptr<Expression>> constructor_arguments;
    // Restricted local stack-only explicit class move.
    bool move_class = false;
    std::string move_source;
    bool owner_mutable = false; // explicit let mut; required for exclusive class loan
    bool field_mutable = false; // actor-owned fields only
    mutable ScalarType scalar_type = ScalarType::I64;
    bool inferred_scalar = false; // resolved by scalar type pass, never assume i64
    bool inferred_val_referent = false; // val inference retains writable nominal contents
    bool inferred_match = false; // match subject or payload; typed by the Option/Result pass
    std::string pending_type_alias; // transparent compile-time alias identity
    std::size_t offset = 0;
    std::string sum_type;
    // Nonempty only for the first capture-free source Task<int> slice.
    // The binding receives the result of exactly one scheduler-owned Task await.
    std::string task_await_name;
    // Nonempty only for the first checked Future<int> pipeline slice. The
    // binding receives the result of exactly one scheduler-owned Future await.
    std::string future_await_name;
    bool assignable = false; // mutable lexical slot, distinct from referent capability
    bool explicit_factory_take = false; // direct owned class result, not a place move or record view loan
    bool declared_mut = false; // written `let mut`; see InferredOwners.hpp
    bool declared_const = false; // written `const` or type-first: a constant initializer must not overflow
    std::string shared_class;
    std::uint32_t coverage_site = kNoCoverageSite;
};

struct ClassField {
    std::string name;
    std::int64_t initial = 0;
    std::unique_ptr<Expression> initializer_expression;
    bool public_member = false;
    ScalarType scalar_type = ScalarType::I64;
    std::string class_name; // unique inline nested class, never a raw handle
    bool int_array = false; // owned opaque handle; never exposed as an int
    bool final_field = false; // fixed field slot: writes rejected by ownership checker
    bool mutable_referent = false; // val aliases final mut; independent of slot fixedness
    bool constructor_argument = false; // declaration-only field supplied by implicit positional constructor
    ScalarType array_element_type = ScalarType::I64;
    std::string array_record_class;
    std::string sum_type;
    std::string shared_class;
};

struct ClassMethod {
    std::string name;
    std::size_t arity = 0; // source arguments, excludes hidden self
    bool public_member = false;
    bool mutable_receiver = false;
    bool static_member = false;
};

// A method that an interface asks for. Only methods without parameters that
// answer int, bool or void are read; see library_interface.
struct InterfaceMethod {
    std::string name;
    std::string result;
    bool mutable_receiver = false;
};

// One name after `implements`. It leaves nothing in the program: calls go to
// the class itself, and a value of an interface type is refused.
struct ImplementedInterface {
    std::string module;
    std::string name;
    bool resolved = false; // the loader has filled in `methods`
    std::vector<InterfaceMethod> methods;
};

struct ClassDecl {
    bool exported = false;
    bool is_struct = false; // `define struct`; see StructLiterals.hpp
    std::vector<ClassMethod> methods;
    std::string name;
    // Up to 16 scalar i64 or owned Array<int> fields.
    // The ordered vector defines the native LLVM struct layout.
    std::vector<ClassField> fields;
    bool explicit_constructor = false;
    bool constructor_exported = false;
    // A constructor with a statement body; see ConstructorBodies.hpp.
    std::string constructor_check; // function run before the object exists, or empty
    bool constructor_fill = false; // method `$fill` runs on the built object
    std::vector<std::string> constructor_parameters;
    std::vector<ScalarType> constructor_parameter_types;
    std::vector<ImplementedInterface> interfaces{};
};

inline const ClassField* constructor_field(const ClassDecl& cls, std::size_t parameter) {
    if (parameter >= cls.constructor_parameters.size()) return nullptr;
    for (const auto& field : cls.fields)
        if (field.constructor_argument && field.name == cls.constructor_parameters[parameter]) return &field;
    return nullptr;
}

// Native source value categories. Future<T> remains a no-IR boundary
// until the compiler can lower nonblocking pinned continuations.
struct SourceType {
    enum class Kind { I64, ActorRef, Future };
    Kind kind = Kind::I64;
    std::string argument;
};

struct ActorSpawnBinding {
    std::string name;
    std::string actor_type;
    SourceType declared_type;
    std::size_t offset = 0;
    bool after_actor_effect = false;
};

struct SourceTaskI64Binding {
    struct Step {
        enum class Kind { Sleep, Cooperate };
        Kind kind;
        std::uint64_t delay_ns;
    };
    std::string name;
    std::unique_ptr<Expression> result;
    std::vector<Step> steps;
    std::size_t offset = 0;
    bool awaited = false;
};

struct SourceFuturePipelineI64Binding {
    std::string name;
    std::string producer_function;
    std::vector<std::string> stages;
    std::vector<types::FuturePipelinePlan> plans;
    std::size_t offset = 0;
    bool root_consumed = false;
    bool awaited = false;
    // Set only after the complete ownership pass succeeds for the compilation
    // unit. Codegen must never consume a merely type-staged plan.
    bool ownership_admitted = false;
    // Deterministic compiler-only snapshot of the exact producer/stage/plan
    // shape authorized by ownership. Any post-admission rewrite must change
    // this value and therefore lose lowering authority.
    std::uint64_t ownership_authority_fingerprint = 0;
};

inline std::uint64_t future_pipeline_authority_fingerprint(
        const SourceFuturePipelineI64Binding& pipeline) noexcept {
    // FNV-1a is used only as a compact stale-proof detector inside one
    // compilation. This is not a cryptographic capability or persisted ABI.
    std::uint64_t hash = UINT64_C(1469598103934665603);
    const auto byte = [&](std::uint8_t value) {
        hash ^= value;
        hash *= UINT64_C(1099511628211);
    };
    const auto u64 = [&](std::uint64_t value) {
        for (unsigned shift = 0; shift < 64; shift += 8)
            byte(static_cast<std::uint8_t>(value >> shift));
    };
    const auto text = [&](std::string_view value) {
        u64(static_cast<std::uint64_t>(value.size()));
        for (unsigned char ch : value) byte(ch);
    };

    const auto auto_type = [&](const auto& self,
                               const types::AutoType& type) -> void {
        byte(static_cast<std::uint8_t>(type.kind));
        byte(type.shareable_domain ? 1u : 0u);
        byte(type.complete_nominal_layout ? 1u : 0u);
        u64(static_cast<std::uint64_t>(type.parameters.size()));
        for (const auto& parameter : type.parameters)
            self(self, parameter);
        u64(static_cast<std::uint64_t>(type.dyn_bounds.size()));
        for (const auto trait : type.dyn_bounds)
            byte(static_cast<std::uint8_t>(trait));
        u64(static_cast<std::uint64_t>(type.negative.size()));
        for (const auto trait : type.negative)
            byte(static_cast<std::uint8_t>(trait));
    };

    text(pipeline.name);
    text(pipeline.producer_function);
    u64(static_cast<std::uint64_t>(pipeline.offset));
    byte(pipeline.root_consumed ? 1u : 0u);
    byte(pipeline.awaited ? 1u : 0u);
    u64(static_cast<std::uint64_t>(pipeline.stages.size()));
    for (const auto& stage : pipeline.stages) text(stage);
    u64(static_cast<std::uint64_t>(pipeline.plans.size()));
    for (const auto& plan : pipeline.plans) {
        u64(plan.declaration_identity);
        u64(plan.pipeline_node_identity);
        auto_type(auto_type, plan.input_type);
        auto_type(auto_type, plan.output_type);
        u64(static_cast<std::uint64_t>(plan.prior_effects.bits));
        u64(static_cast<std::uint64_t>(plan.stage_effects.bits));
        u64(static_cast<std::uint64_t>(plan.cumulative_effects.bits));
        byte(static_cast<std::uint8_t>(plan.effect_provenance));
        byte(static_cast<std::uint8_t>(plan.input_ownership));
        byte(static_cast<std::uint8_t>(plan.produced_future_ownership));
        byte(static_cast<std::uint8_t>(plan.produced_future_provenance));
        byte(plan.flattens_future ? 1u : 0u);
        byte(plan.root_stage ? 1u : 0u);
    }
    // Reserve zero for "never authorized".
    return hash == 0 ? UINT64_C(1) : hash;
}

struct ActorSend {
    std::string reference;
    std::unique_ptr<Expression> payload;
    std::size_t offset = 0;
};
// Preserve the sequence of source-visible actor effects. Separating sends
// from stops changes program behavior and can hide use-after-stop errors.
struct ActorAction {
    enum class Kind { Send, Stop, Spawn, GracefulStop };
    Kind kind;
    std::size_t index = 0;
};

// One step of an actor hook, in source order.
struct ActorFieldWrite {
    std::string field; // actor field, or the new name when binds_local
    std::unique_ptr<Expression> expression;
    std::size_t offset = 0;
    bool binds_local = false; // `val name = <int>;`, visible to later steps
};

struct Statement {
    enum class Kind { Call, FieldWrite, ScalarWrite, Defer, Conditional, ScopedLocal, ArrayCommitFilled, ForEach, ForIndex, Loop, Break, Continue, Return, Throw, UsingTelemetrySpan, TelemetryLogInfo };
    Kind kind;
    // Scoped scalar or readonly leaf record. ForEach uses an implicit element
    // binding (no initializer); expression is its named array source and
    // then_statements is the body. No owning scoped class drop is implied.
    std::unique_ptr<LocalBinding> branch_local;
    std::unique_ptr<Expression> expression;
    std::string receiver;
    std::string field;
    // UsingTelemetrySpan or TelemetryLogInfo: literal operation/log message;
    // alias is compile-time-only;
    // no guest-visible pointer, dynamic handle or actor message transfer.
    std::string telemetry_operation;
    // Throw: the literal message of `throw! new Error("...")`. Any other String
    // message is `expression`, and this is empty.
    std::string throw_message;
    // ForIndex: branch_local initializer, condition and checked next value.
    std::unique_ptr<Expression> loop_step;
    // Dedicated compiler intrinsic, never lowered as a guest-callable
    // function: rt array_commit_filled(class_owner, length, v0, v1, v2, v3).
    // Exactly four Array<int> fields in class declaration order.
    std::unique_ptr<Expression> array_commit_length;
    std::vector<std::unique_ptr<Expression>> array_commit_values;
    std::size_t offset = 0;
    // A bounded synchronous if/else statement. Arms contain checked field
    // writes or direct calls; local declarations and suspension fail closed.
    std::unique_ptr<Expression> condition;
    std::unique_ptr<Expression> condition_lhs; // stacked equality-only compatibility
    std::unique_ptr<Expression> condition_rhs;
    std::vector<Statement> then_statements;
    std::vector<Statement> else_statements;
    // Only statically lowered factory callbacks carry this marker.
    // Ordinary delayed direct calls retain their legacy contract.
    bool static_defer_factory = false;
    // The explicit update arrow currently supports proven intrinsic scalar
    // bindings only. The scalar and ownership passes still check each store.
    bool scalar_update_arrow = false;
    // Counters set by CoveragePlanV1.hpp: this statement, its true arm, and its
    // false path (an else arm or a missing else). A for loop keeps the update
    // clause in coverage_else; its initializer is branch_local.
    std::uint32_t coverage_site = kNoCoverageSite;
    std::uint32_t coverage_then = kNoCoverageSite;
    std::uint32_t coverage_else = kNoCoverageSite;
};

// Side-effect-free equality guard with return-only taken branch.
// All locals and ordinary statements precede guards; branch-local objects
// and suspension remain unsupported until path-sensitive cleanup is proven.
struct GuardedReturn {
    // The new else-free 'guard cond { return value; }' is an early exit on
    // FALSE. Legacy 'if cond { return value; } fi' returns on TRUE.
    // Keep the polarity explicit: AST paths, typers and cleanup are shared.
    bool return_on_false = false;
    std::unique_ptr<Expression> condition;
    std::unique_ptr<Expression> lhs; // stacked equality-only compatibility
    std::unique_ptr<Expression> rhs;
    std::unique_ptr<Expression> result;
    std::size_t offset = 0;
    std::size_t return_offset = 0; // the return marker; offset is the `if`
    std::uint32_t coverage_site = kNoCoverageSite;
    std::uint32_t coverage_then = kNoCoverageSite;
    std::uint32_t coverage_else = kNoCoverageSite;
    std::uint32_t coverage_return = kNoCoverageSite;
};

// Experimental LLVM AOT-only, single-owner scalar loop frame. The grammar
// admits only one val i64 counter, a constant upper bound and a +1 body.
// No borrowed pointer, object owner, dynamic call or cleanup crosses a yield.
struct ScalarWhileLoop {
    std::string counter;
    std::int64_t initial = 0;
    std::int64_t upper_bound = 0;
};

// Hosted trusted-main only: fresh actor, checked READY, physical stop/join,
 // then increment a bounded scalar counter. The actor ID is never a guest slot.
struct BoundedActorChurnLoop {
    std::string counter;
    std::int64_t initial = 0;
    std::int64_t upper_bound = 0;
    ActorSpawnBinding worker;
};

struct Function {
    std::string name;
    std::vector<GenericParameter> generic_parameters;
    std::unique_ptr<ScalarWhileLoop> scalar_while;
    std::unique_ptr<BoundedActorChurnLoop> bounded_actor_churn;
    std::vector<Parameter> parameters;
    std::vector<LocalBinding> locals;
    std::vector<Statement> statements;
    std::vector<GuardedReturn> early_returns;
    std::vector<ActorSpawnBinding> actor_spawns;
    // First executable source Task slice: one capture-free Task<int> in trusted
    // zero-argument main, submitted before ordinary locals and awaited once.
    std::vector<SourceTaskI64Binding> source_tasks;
    // Compiler-staged actor-only suspension edge. This is not a runtime
    // capability or a codegen-ready continuation: LLVM emission MUST deny
    // any actor carrying this marker until actor-owned frame lowering exists.
    std::string actor_task_await_name;
    // First executable Future-aware value-pipeline slice. Async producers are
    // compiled as scheduler work; sync unary stages execute on that carrier.
    std::vector<SourceFuturePipelineI64Binding> future_pipelines;
    bool async_source_i64 = false;
    /* Restricted lifecycle-await slice: exactly one actor lifecycle suspension. */
    std::string ready_await_actor;
    std::size_t ready_await_offset = 0;
    std::string done_await_actor;
    std::size_t done_await_offset = 0;
    // Records the syntactic protocol witness; codegen receives only a
    // checked SourceActorReadyControl resolution, not a magic name.
    NativeAwaitForm ready_await_form = NativeAwaitForm::None;
    // Non-Copy lexical Future<void> from a previously spawned actor's
    // get_ready(). The compiler consumes it into the existing CONTROL
    // continuation; it is never represented as an untyped i64 guest value.
    std::string ready_future_name;
    std::string ready_future_actor;
    std::vector<ActorSend> actor_sends;
    std::vector<std::string> actor_stops;
    std::vector<ActorAction> actor_actions; // source order of send/stop/late spawn
    std::vector<ActorFieldWrite> actor_field_writes;
    bool returns_void = false;
    ScalarType return_type = ScalarType::I64;
    std::string pending_return_type_alias;
    std::string return_class; // immutable leaf record handle; never a stack pointer
    // Single-frame native i64 throw; no nested exceptions or suspension.
    std::unique_ptr<Expression> caught_throw_value;
    std::string catch_binding;
    std::vector<Statement> caught_throw_defers;
    std::unique_ptr<Expression> result;
    std::size_t offset = 0;
    bool exported = false;
    std::string method_owner; // compiler-owned class method privilege, never source syntax
    bool static_member = false; // no hidden receiver; retains nominal visibility
    bool native_internal = false; // linker-owned private imported implementation
    bool foreign_import = false; // exact approved C symbol, declaration-only, never guest-implemented
    // Explicit compiler-owned host C u32 trampoline, never the guest i64 ABI.
    // Only the browser v1 ABI version symbol is admitted in the first slice.
    std::string c_export_u32_symbol;
    FunctionEffects declared_effects{};
    bool has_declared_effects = false;
    bool declared_pure = false; // written `pure fnc`; checked by check_effects
    std::string return_sum;
    bool has_terminal_return = false;
    std::size_t return_offset = 0; // the final return marker, if there is one
    std::uint32_t coverage_entry = kNoCoverageSite;
    std::uint32_t coverage_return = kNoCoverageSite;
    // The result is a read of a field of the sole incoming class loan.
    // Its caller retains that loan until the last use of the local view.
    bool borrowed_scalar_result = false;
};

// Rechecked by both parser admission and LLVM codegen, including forged ASTs.
inline bool valid_bounded_actor_churn(const Function& fn) {
    if (!fn.bounded_actor_churn) return false;
    const auto& loop = *fn.bounded_actor_churn;
    if (fn.name != "main" || !fn.exported || fn.foreign_import ||
            fn.native_internal || fn.async_source_i64 || fn.returns_void ||
            fn.return_type != ScalarType::I64 || !fn.return_class.empty() ||
            !fn.return_sum.empty() || !fn.pending_return_type_alias.empty() ||
            !fn.method_owner.empty() || !fn.c_export_u32_symbol.empty() ||
            !fn.parameters.empty() || !fn.generic_parameters.empty() ||
            fn.has_declared_effects || fn.scalar_while || fn.locals.size() != 1 ||
            !fn.statements.empty() || !fn.early_returns.empty() ||
            !fn.actor_spawns.empty() || !fn.actor_actions.empty() ||
            !fn.actor_sends.empty() || !fn.actor_stops.empty() ||
            !fn.actor_field_writes.empty() || !fn.source_tasks.empty() ||
            !fn.actor_task_await_name.empty() || !fn.future_pipelines.empty() ||
            !fn.ready_await_actor.empty() || !fn.done_await_actor.empty() ||
            !fn.ready_future_name.empty() || !fn.ready_future_actor.empty() ||
            fn.ready_await_form != NativeAwaitForm::None ||
            fn.caught_throw_value || !fn.caught_throw_defers.empty() ||
            !fn.catch_binding.empty() || loop.initial < 0 ||
            loop.upper_bound < loop.initial || loop.upper_bound > 1024)
        return false;
    const auto& local = fn.locals.front();
    return !loop.counter.empty() && local.name == loop.counter &&
        (local.assignable || local.owner_mutable) && !local.heap_owned &&
        !local.native_box_i64 && !local.int_array && !local.record_view &&
        !local.new_class && !local.move_class && local.move_source.empty() &&
        local.class_name.empty() && local.sum_type.empty() &&
        local.pending_type_alias.empty() && local.task_await_name.empty() &&
        local.future_await_name.empty() && local.constructor_arguments.empty() &&
        local.scalar_type == ScalarType::I64 && local.initializer &&
        local.initializer->kind == Expression::Kind::Integer &&
        local.initializer->integer == loop.initial && fn.result &&
        fn.result->kind == Expression::Kind::Variable &&
        fn.result->name == loop.counter && !loop.worker.name.empty() &&
        loop.worker.name != loop.counter && !loop.worker.actor_type.empty() &&
        !loop.worker.after_actor_effect &&
        loop.worker.declared_type.kind == SourceType::Kind::ActorRef &&
        loop.worker.declared_type.argument == loop.worker.actor_type;
}

/** Frozen scheduler tier, distinct from ActorGroup-wide parallelism. */
enum class MaxActorThreads : std::uint8_t { LOW = 1, MEDIUM = 2, HIGH = 3 };

/** `upgrade from (int a, int b) as |old, s| -> { ... }`, or `downgrade to`.
 *  `header` is the complete other schema. Each write builds one field of the
 *  new state from fields of the state being read; a field that is not written
 *  is carried by name, or starts at its literal (atto-spec proposal
 *  actor-upgrade-from-syntax-v1). */
struct ActorMigration {
    bool reverse = false;
    std::vector<std::string> header;
    std::vector<ActorFieldWrite> writes;
    std::unordered_set<std::string> dropped;
    std::size_t offset = 0;
};

enum class ActorIngress { LegacyI64, MailString };

inline constexpr char native_http_method_slot[] = "$http_exchange_method";
inline constexpr char native_http_target_slot[] = "$http_exchange_target";

// A sealed state loan is synchronous. Actions operate only on the actor's
// typed scalar state slots and do not survive a receive suspension.
struct ActorStateAction {
    enum class Kind { Write, Conditional };
    Kind kind = Kind::Write;
    std::size_t offset = 0;
    std::string field;
    std::unique_ptr<Expression> expression;
    std::vector<ActorStateAction> then_actions;
    std::vector<ActorStateAction> else_actions;
};
struct ActorStateGuard {
    bool writable = false;
    std::string result_binding;
    std::vector<ActorStateAction> actions;
    std::unique_ptr<Expression> result;
};
struct ActorHttpStep {
    enum class Kind { Claim, Body, Guard, Header, Sleep };
    Kind kind;
    std::uint64_t operand = 0; // guard/header index or timer nanoseconds
};

struct ActorHttpHeaderWrite {
    std::unique_ptr<Expression> name;
    std::unique_ptr<Expression> value;
};

struct ActorHttpResponse {
    bool end_after_response = false;
    std::string forwarder;
    std::unique_ptr<Expression> status;
    std::unique_ptr<Expression> content_type;
    std::unique_ptr<Expression> body;
};

struct HttpResponseForwarder {
    std::string name;
    std::string content_type;
    bool exported;
};

enum class ActorExecutionDomain { Shared, Isolated };

struct ActorDecl {
    std::string name;
    // Linked symbol identities may be prefixed for uniqueness. Preserve the
    // stable source-qualified HTTP actor name for runtime handler resolution.
    std::string qualified_http_name;
    ActorExecutionDomain execution_domain = ActorExecutionDomain::Shared;
    // The scalar ActorRef API remains int-only. String ingress is a distinct
    // hosted DATA entry with an invocation-owned String region.
    ActorIngress ingress = ActorIngress::LegacyI64;
    // Retain an explicit receives header independently from the ABI ingress.
    std::optional<ScalarType> declared_mail_payload;
    bool claims_http_exchange = false;
    bool unary_http = false; // typed request ingress and exactly one returned response
    bool serial_receive = false; // one logical receive permit across suspension
    bool sealed_state = false;
    bool state_read_effect = false;
    bool state_write_effect = false;
    std::vector<ActorStateGuard> state_guards;
    std::vector<ActorHttpStep> http_steps;
    bool http_timer_continuation = false;
    std::string http_body_binding;
    std::vector<ActorHttpHeaderWrite> http_header_writes;
    std::unique_ptr<ActorHttpResponse> http_response;
    // The trusted host supplies the connection per actor incarnation. The
    // source binding is consumed only by this terminal socket read.
    std::optional<std::uint64_t> hosted_socket_deadline_ns;
    bool canonical_receive() const { return sealed_receive || ingress != ActorIngress::LegacyI64; }
    // `define serial actor`. Every native handler already runs to completion
    // before the next message and the mailbox is the only way in, so this
    // changes neither the emitted code nor how state is reached: a serial
    // actor uses handle_state like any other.
    bool serial = false;
    std::vector<LocalBinding> fields; // bounded, actor-confined integer slots
    Function on_message; // exactly one synchronous pub on_message(int): int
    // Written as receive(ActorMail<int>): void. on_message then holds its
    // lowering: `mail.value` is the parameter and the self.send value (0 if
    // none) is the turn result the runtime records.
    bool sealed_receive = false;
    // The source has a self.send. Without one the turn result is a filler 0.
    bool replies = false;
    // `on_start(): void`, or null. Its steps run once per incarnation, after
    // the field initializers and before the first message. A hot upgrade keeps
    // the incarnation, so it never runs this again.
    std::unique_ptr<Function> on_start;
    std::vector<ActorMigration> migrations;
    std::size_t offset = 0;
    MaxActorThreads max_actor_threads = MaxActorThreads::LOW;
    // Native synchronous logical receiver frames. Lifetime 0 means uncapped.
    std::uint32_t frame_budget = 16;
    std::uint32_t lifetime_frame_budget = 0;
    bool explicit_frame_budget = false;
};

// Compiler-only structural contract evidence for the native i64 subset.
// Contract declarations do not allocate runtime objects or generate LLVM IR.
struct ContractMethod {
    std::string name;
    std::vector<Parameter::Mode> parameter_modes;
};

struct ModuleContract {
    std::string name;
    std::vector<ContractMethod> methods;
};

// Compiler-only type declarations. Neither traits nor interfaces nor
// transparent scalar aliases create runtime values, LLVM globals or
// constructors. The native scalar backend records the distinct source kinds
// without claiming full generic/typeclass or cross-unit linker support.
struct TypeOnlyDecl {
    enum class Kind { Alias, Trait, Interface };
    struct Field {
        std::string name;
        std::string type_name; // scalar or transparent scalar alias; unresolved
    };
    struct Constraint {
        enum class Kind { MinInclusive, MaxInclusive };
        Kind kind = Kind::MinInclusive;
        std::int64_t value = 0;
    };
    struct Method {
        std::string name;
        std::vector<std::string> parameter_types;
        std::string return_type;
    };
    Kind kind = Kind::Alias;
    std::string name;
    std::string module_name; // empty for root; captured at declaration site
    bool exported = false;
    std::string alias_target; // native v1 accepts int/bool or another alias
    std::vector<Constraint> constraints; // canonical min then max, compiler-only
    std::vector<std::string> parents;
    std::vector<Method> methods;
    // Declaration-only slots; no implicit runtime shape or nominal ABI cast.
    std::vector<Field> fields{};
};

// First AOT-only resumable source slice. No owned borrows, calls, FFI,
// lexical cleanup or actor scheduler integration is admitted yet.
// The host supplies a zeroed, single-owner two-i64 continuation frame.
struct CooperativeScalarLoop {
    std::string name;
    std::string variable;
    std::int64_t initial = 0;
    std::size_t offset = 0;
};

// Generator-v1 delegation is restricted to named, zero-argument, side-effect-
// free literal generators in the same translation unit. The parser resolves
// these ordered steps into bounded scalar yields before LLVM emission; general
// iterator ownership and cleanup have NOT been lowered.
struct ScalarGeneratorStep {
    bool delegate = false;
    std::string target;
    std::int64_t value = 0;
};

// Native generator v1 deliberately starts with a value-only, zero-capture
// Iterator<int> activation. Each activation is represented by a caller-owned,
// pinned frame in LLVM IR; no native stack or tracing-GC object survives a pull.
struct ScalarGenerator {
    std::string name;
    std::vector<ScalarGeneratorStep> steps;
    std::vector<std::int64_t> yields;
    std::size_t offset = 0;
    bool exported = false;
};

struct ModuleImport {
    bool selected_class = false;
    // `import type Point from "./shapes.atto";` binds one struct. selected_class is also set.
    bool selected_struct = false;
    // `import fnc name [as alias] from "path";` binds one pub function by name.
    bool selected_function = false;
    // `import extension name [as alias] from "path";` activates one extension method.
    bool selected_extension = false;
    // `import namespace name [as alias] from "./path";` binds one file's public view.
    bool namespace_file = false;
    std::string selected_module;
    std::string local_name;
    std::string path;
    std::size_t offset = 0;
    bool package_selector = false;
};

// Extension methods on int, bool and string; see ScalarExtensionMethods.hpp.
struct ScalarExtensions {
    struct Declaration { std::size_t offset = 0; bool exported = false; };
    std::map<std::string, Declaration> declared; // by method name
    // Member offsets that are legal only as extension calls.
    std::set<std::size_t> pending;
    // The calls need other files' declarations; the module loader lowers them.
    bool deferred = false;
};

// Syntax-only namespace import. No host, AOT or guest namespace authority is
// obtained from a parsed source string. The backend must reject this record
// until a verified v2 package manifest/lockfile graph supplies immutable
// source ownership, pins and typed physical-provider resolution.
struct NamespaceImportSyntax {
    std::string namespace_name;
    std::string local_name;
    std::string package_selector;
    std::size_t offset = 0;
};

struct TypeConstraintDescriptor {
    std::string schema_id;
    std::string qualified_type_name;
    std::string representation;
    std::string canonical;
    std::string fingerprint;
    bool validation_required = true;
};

struct FileExport {
    enum class Visibility { Public, Package };
    enum class Kind { Inferred, Class, Fnc };
    std::string name;
    Visibility visibility = Visibility::Public;
    Kind kind = Kind::Inferred;
    std::size_t offset = 0;
};

// Distinct nominal *value-schema* declaration, never an inverted class
// alias. This parser milestone records type/field/mutability intent only;
// source lowering remains denied until the production parser and ownership verifier admit it.
enum class InvertedScalarKind { I64, Bool, F64 };
struct InvertedStructField {
    std::string name;
    InvertedScalarKind type = InvertedScalarKind::I64;
    bool mutable_field = false; // unmarked fields are implicit immutable val
    std::size_t offset = 0;
};
struct InvertedStructDecl {
    std::string name;
    std::vector<InvertedStructField> fields;
    bool exported = false;
    std::size_t offset = 0;
};

// One strictly local and bounded source-to-MIR slice. These are parsed
// production source operations, NOT LLVM IR or a compiler authorization;
// an independent typed HIR/MIR verifier must admit the complete stream.
// Exact typed scalar payload carried from production parsing into typed MIR.
// F64 is represented by its IEEE-754 binary64 bit pattern; no host float
// conversion is permitted in the frontend or in schema admission.
struct InvertedScalarLiteral {
    InvertedScalarKind type = InvertedScalarKind::I64;
    std::uint64_t bits = 0;
};
struct InvertedSourceOperation {
    enum class Kind { Push, WriteField, EraseSwap, ReturnRead };
    Kind kind = Kind::Push;
    std::size_t index = 0;
    std::string field;
    // Legacy two-i64 bridge fields retained until its guest emitter is retired.
    std::array<std::int64_t, 2> values{};
    std::int64_t value = 0;
    // Authoritative typed representation for heterogeneous source operations.
    std::vector<InvertedScalarLiteral> typed_values;
    std::optional<InvertedScalarLiteral> typed_value;
};
struct InvertedSourceMain {
    std::string schema_name;
    std::string owner_name;
    std::size_t capacity = 0;
    std::vector<InvertedSourceOperation> operations;
};

// Closed scalar task scope. Both activations store only owned i64 values.
struct NativeContinuationProgram {
    enum class Operation { Read, Write, Join, Sleep, Readable, Cooperate,
                           Store, Branch, Jump, Backedge, IteratorNext, IteratorClose, Yield,
                           CriticalEnter, CriticalLeave, CriticalReturn,
                           BeginRead, BeginWrite, AwaitChannel };
    struct Step {
        Operation operation;
        std::string binding;
        std::unique_ptr<Expression> value;
        std::uint64_t delay_ns = 0;
        std::size_t target = 0; // branch destination or frame-local channel receipt
    };
    struct Activation {
        std::vector<Step> steps;
        std::unique_ptr<Expression> result;
    };
    std::uint32_t capacity = 0;
    bool data_channel = false;
    bool async_iterator = false;
    bool critical_gate = false;
    bool channel_futures = false;
    Activation root;
    Activation child;
};
struct VerifiedProtocol;
struct VerifiedProtocolActor;
struct VerifiedProtocolGuest;

struct Program {
    // Host-selected: bound guest call depth and report exhaustion as status 75.
    bool bounded_guest_recursion = false;
    std::optional<NativeContinuationProgram> native_continuation;
    // Host compilation authority, injected by the trusted CLI/loader only.
    // Source code cannot forge this bit; parsed programs default denied.
    bool foreign_i64_granted = false;
    // M2a: same nominal HIR is consumed by canonical parser, existing
    // ownership checker and LLVM backend. No raw pointer-as-i64 may enter
    // ordinary source Expression or ScalarType storage.
    std::unique_ptr<pointer_int_aot::Plan> pointer_int_plan;
    std::vector<FileExport> exports;
    std::vector<ModuleImport> imports;
    std::vector<NamespaceImportSyntax> namespace_imports;
    std::vector<CooperativeScalarLoop> cooperative_loops;
    std::vector<ScalarGenerator> generators;
    std::string namespace_name;
    std::size_t linked_units = 1; // source files combined by the module loader
    std::string module;
    bool module_exported = false;
    std::vector<ClassDecl> classes;
    std::vector<ActorDecl> actors;
    std::vector<HttpResponseForwarder> http_response_forwarders;
    std::vector<std::shared_ptr<const VerifiedProtocol>> protocols;
    std::vector<std::shared_ptr<const VerifiedProtocolActor>> protocol_actors;
    std::shared_ptr<const VerifiedProtocolGuest> protocol_guest;
    std::vector<Function> functions;
    ScalarExtensions scalar_extensions;
    std::vector<ModuleContract> contracts;
    std::vector<TypeOnlyDecl> type_only_declarations;
    std::vector<TypeConstraintDescriptor> type_constraint_descriptors;
    std::vector<std::string> conforms;
    std::vector<NativeSumType> sum_types;
    // Compiler-owned staged inverted schema/operation descriptors. Current
    // production source parser still fails closed; this is not a guest feature.
    std::vector<InvertedStructDecl> inverted_structs;
    std::optional<InvertedSourceMain> inverted_main;
};

// Reject unqualified imports, other source profiles and forged handler layouts.
inline bool valid_bounded_actor_churn_program(const Program& source, const Function& fn) {
    if (!valid_bounded_actor_churn(fn) || source.functions.size() != 1 ||
            source.actors.size() != 1 || !source.imports.empty() ||
            !source.namespace_imports.empty() || !source.exports.empty() ||
            !source.module.empty() || !source.namespace_name.empty() ||
            !source.classes.empty() || !source.generators.empty() ||
            !source.cooperative_loops.empty() || !source.sum_types.empty() ||
            !source.contracts.empty() || !source.conforms.empty() ||
            !source.type_only_declarations.empty() ||
            !source.type_constraint_descriptors.empty() ||
            source.native_continuation || source.pointer_int_plan ||
            source.inverted_main || !source.inverted_structs.empty())
        return false;
    const auto& actor = source.actors.front();
    const auto& handler = actor.on_message;
    return actor.name == fn.bounded_actor_churn->worker.actor_type &&
        !actor.fields.empty() && actor.fields.size() <= 4096 &&
        actor.ingress != ActorIngress::MailString &&
        handler.locals.size() <= 4096 - actor.fields.size() &&
        !handler.async_source_i64 && !handler.bounded_actor_churn &&
        handler.actor_task_await_name.empty() && handler.source_tasks.empty() &&
        handler.future_pipelines.empty() && handler.ready_await_actor.empty() &&
        handler.done_await_actor.empty();
}

// Parse a constrained native subset: i64 expressions, call-scoped borrows and
// bounded multi-field i64 classes and trusted, synchronous actor send/stop.
// Actors remain incompatible with wasm32. The only admitted source suspension
// is one zero-local actor lifecycle await in trusted zero-argument main:
// direct/typed get_ready readiness or explicit ActorRef.get_done().
// Host-only first declaration inspection; never returns a Program or validates callable bodies.
std::vector<std::string> inspect_par_unary_graph_rows(std::string_view source);

Program parse_program(std::string_view source, bool experimental_owned_int = false,
                      bool experimental_rt_scalar_loop = false,
                      bool experimental_pointer_int_aot = false,
                      int language_version = 0);

// Standalone opt-in strict signed-i64 verified source; never ordinary fallback.
Program parse_verified_strict_i64(std::string_view source, int language_version = 0);

// Standalone host protocol artifact admission. Scalar main is optional.
Program parse_verified_protocol_actor_library(std::string_view source, int language_version = 0);

// The methods of the pub interface `name` in a library source, with those of
// its parents. The rest of the source is not compiled.
std::vector<InterfaceMethod> library_interface(std::string_view source, const std::string& name);

// A file may open with `define module X as ... end` and go on with other
// declarations. The parser then returns the module alone and reports its source
// range in `leading`; the loader parses the rest with X in `bound`.
struct InlineModules {
    struct Range { std::size_t begin = 0, end = 0; };
    std::vector<std::string> bound;
    std::optional<Range> leading;
};

// Internal module-linking stages: syntax trees are NOT admitted for codegen.
// resolve_and_validate_program must run after all module names are resolved.
Program parse_unresolved_program(std::string_view source, bool experimental_owned_int = false,
                                 bool experimental_rt_scalar_loop = false,
                                 bool experimental_pointer_int_aot = false,
                                 int language_version = 0,
                                 bool relative_import_unit = false,
                                 bool legacy_source = false, bool package_export_unit = false,
                                 InlineModules* inline_modules = nullptr);
// HOST-ONLY preparatory AST: caller must supply already authenticated frozen
// source bytes, and only the verified package graph may consume the result.
// Unlike parse_program(), this must never authorize IR or guest execution.
Program parse_verified_namespace_source_unresolved(std::string_view authenticated_source);
void resolve_and_validate_program(Program& program);

} // namespace oreslang
