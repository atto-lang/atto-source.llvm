#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include "oreslang/types/FunctionEffects.hpp"
#include "oreslang/types/NativeHasFutureContract.hpp"

namespace oreslang {

// Deliberately restricted native scalar expression AST. The source type system
// distinguishes int and bool even though the initial same-module ABI canonicalizes
// both into i64 slots/results; bool values are always normalized to 0 or 1.
enum class ScalarType { I64, Bool, String };

/* Compiler half of the fixed detached send continuation ABI. Runtime storage
 * independently pins the same 16-word bound in SourceActorBootstrap.h. */
inline constexpr std::size_t kNativeDetachedScalarWords = 16;
inline constexpr std::size_t kNativeDetachedMaxPcs = 4;

// Sum payloads are values, never untyped integer handles or class pointers.
struct NativeSumType {
    enum class Kind { Option, Result };
    Kind kind = Kind::Option;
    std::string name;
    ScalarType value_type = ScalarType::I64;
    ScalarType error_type = ScalarType::I64;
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

struct Expression {
    enum class Kind {
        Integer, Boolean, String, Console, Variable,
        Negate, LogicalNot,
        Add, Subtract, Multiply,
        Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual,
        LogicalAnd, LogicalOr, LogicalXor,
        Conditional,
        Call, ArrayCall, RecordConstruct, SumConstruct, SumAccess, Copy, Take, Share, Borrow, BorrowMut, Field
    };
    Kind kind;
    std::size_t offset = 0;
    std::int64_t integer = 0;
    bool boolean = false;
    mutable ScalarType resolved_type = ScalarType::I64;
    mutable std::string resolved_class;
    std::string name;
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
    std::vector<GenericTypeArgument> type_arguments;
    bool type_arguments_present = false;
    mutable std::string sum_type;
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
};

// Immutable, lexical i64 slot with initializer-before-publication semantics.
struct LocalBinding {
    std::string name;
    std::unique_ptr<Expression> initializer;
    bool heap_owned = false;
    bool int_array = false; // non-Copy owned i64-slot array local, no escape
    ScalarType array_element_type = ScalarType::I64; // int value or checked immutable String handle
    std::string array_record_class;
    bool record_view = false; // class-valued initializer: leaf view or uniquely owned array-containing call result
    std::string class_name; // only stack-constructed, bounded multi-field i64 class
    bool new_class = false;
    // Pure scalar constructor arguments, evaluated once at call site.
    std::vector<std::unique_ptr<Expression>> constructor_arguments;
    // Restricted local stack-only explicit class move.
    bool move_class = false;
    std::string move_source;
    bool owner_mutable = false; // explicit let mut; required for exclusive class loan
    bool field_mutable = false; // actor-owned fields only
    ScalarType scalar_type = ScalarType::I64;
    std::string pending_type_alias; // transparent compile-time alias identity
    std::size_t offset = 0;
    std::string sum_type;
    bool assignable = false; // mutable lexical slot, distinct from referent capability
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
};

struct ClassMethod {
    std::string name;
    std::size_t arity = 0; // source arguments, excludes hidden self
    bool public_member = false;
    bool mutable_receiver = false;
};

struct ClassDecl {
    bool exported = false;
    std::vector<ClassMethod> methods;
    std::string name;
    // Up to 16 scalar i64 or owned Array<int> fields.
    // The ordered vector defines the native LLVM struct layout.
    std::vector<ClassField> fields;
    bool explicit_constructor = false;
    bool constructor_exported = false;
    std::vector<std::string> constructor_parameters;
    std::vector<ScalarType> constructor_parameter_types;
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
};
struct ActorSend {
    std::string reference;
    std::unique_ptr<Expression> payload;
    std::size_t offset = 0;
    // First native send_async source slice: direct await only. This records
    // mailbox-admission suspension semantics without pretending the compiler
    // can yet materialize a general storable Future<void> value.
    bool await_admission = false;
};

/* First executable native source-select slice: exactly two selectable
 * ActorRef.send_async(i64) arms in trusted zero-argument main. Payloads/results
 * are Copy scalar trees; each arm explicitly stops both actor refs before its
 * terminal scalar return. General Selectable<T>/Channel/stream lowering stays
 * fail-closed. */
struct NativeSelectSendArm {
    std::string actor;
    std::unique_ptr<Expression> payload;
    std::vector<std::string> stops;
    std::unique_ptr<Expression> result;
    std::size_t offset = 0;
};
struct NativeSelectSend2 {
    std::vector<NativeSelectSendArm> arms;
    std::size_t offset = 0;
};
// Preserve the sequence of source-visible actor effects. Separating sends
// from stops changes program behavior and can hide use-after-stop errors.
struct ActorAction {
    enum class Kind { Send, Stop };
    Kind kind;
    std::size_t index = 0;
};

/*
 * Explicit compiler await-PC catalog. Legacy singleton fields below remain
 * during staged migration, but every admitted await must have exactly one row
 * here so validation/codegen never infer suspension structure from unrelated
 * booleans or magic field combinations.
 */
struct NativeAwaitSite {
    enum class Kind {
        DirectSendAdmission,
        StoredSendAdmission,
        Ready,
        Done
    };
    Kind kind = Kind::DirectSendAdmission;
    std::size_t offset = 0;
    std::size_t action_index = 0; // actor-action boundary at suspension
    std::string actor;
};

struct ActorFieldWrite {
    std::string field;
    std::unique_ptr<Expression> expression;
    std::size_t offset = 0;
};

struct Statement {
    enum class Kind { Call, FieldWrite, ScalarWrite, Defer, Conditional, ScopedLocal, ArrayCommitFilled, ForEach, ForIndex, Return };
    Kind kind;
    // Scoped scalar or readonly leaf record. ForEach uses an implicit element
    // binding (no initializer); expression is its named array source and
    // then_statements is the body. No owning scoped class drop is implied.
    std::unique_ptr<LocalBinding> branch_local;
    std::unique_ptr<Expression> expression;
    std::string receiver;
    std::string field;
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
};

/*
 * First compiled native source selection slice. This is deliberately the
 * nonblocking `try select` form with exactly one ActorRef.send_async(i64)
 * operation and one default arm. The branch bodies are checked synchronous
 * scalar effects; no suspension or arm-local ownership may escape.
 */
struct NativeTrySelectSite {
    std::size_t offset = 0;
    std::string actor;
    std::unique_ptr<Expression> payload;
    std::vector<Statement> send_branch;
    std::vector<Statement> default_branch;
};

// Side-effect-free equality guard with return-only taken branch.
// All locals and ordinary statements precede guards; branch-local objects
// and suspension remain unsupported until path-sensitive cleanup is proven.
struct GuardedReturn {
    std::unique_ptr<Expression> condition;
    std::unique_ptr<Expression> lhs; // stacked equality-only compatibility
    std::unique_ptr<Expression> rhs;
    std::unique_ptr<Expression> result;
    std::size_t offset = 0;
};

// Experimental LLVM AOT-only, single-owner scalar loop frame. The grammar
// admits only one val i64 counter, a constant upper bound and a +1 body.
// No borrowed pointer, object owner, dynamic call or cleanup crosses a yield.
struct ScalarWhileLoop {
    std::string counter;
    std::int64_t initial = 0;
    std::int64_t upper_bound = 0;
};

struct Function {
    std::string name;
    std::vector<GenericParameter> generic_parameters;
    std::unique_ptr<ScalarWhileLoop> scalar_while;
    std::vector<Parameter> parameters;
    std::vector<LocalBinding> locals;
    std::vector<Statement> statements;
    std::vector<GuardedReturn> early_returns;
    std::vector<ActorSpawnBinding> actor_spawns;
    /*
     * Legacy compatibility witnesses for currently specialized lowerings.
     * await_sites is the authoritative suspension/PC catalog; validation
     * requires these fields to agree exactly until migration is complete.
     */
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
    // Linear Future<void> from ActorRef.send_async(i64). Submission starts at
    // declaration; await consumes the opaque scheduler-owned admission Future.
    std::string send_future_name;
    std::string send_future_actor;
    std::unique_ptr<Expression> send_future_payload;
    std::size_t send_future_submit_offset = 0;
    std::size_t send_future_await_offset = 0;
    std::size_t send_future_await_action_index = 0;
    std::vector<NativeAwaitSite> await_sites;
    std::unique_ptr<NativeTrySelectSite> try_select;
    std::unique_ptr<NativeSelectSend2> select_send2;
    std::vector<ActorSend> actor_sends;
    std::vector<std::string> actor_stops;
    std::vector<ActorAction> actor_actions; // source order of send/stop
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
    bool native_internal = false; // linker-owned private imported implementation
    FunctionEffects declared_effects{};
    bool has_declared_effects = false;
    std::string return_sum;
};

/** Frozen scheduler tier, distinct from ActorGroup-wide parallelism. */
enum class MaxActorThreads : std::uint8_t { LOW = 1, MEDIUM = 2, HIGH = 3 };

struct ActorDecl {
    std::string name;
    std::vector<LocalBinding> fields; // bounded, actor-confined integer slots
    Function on_message; // exactly one synchronous pub on_message(int): int
    std::size_t offset = 0;
    MaxActorThreads max_actor_threads = MaxActorThreads::LOW;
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

struct ModuleImport {
    bool selected_class = false;
    std::string selected_module;
    std::string local_name;
    std::string path;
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

struct Program {
    std::vector<ModuleImport> imports;
    std::vector<CooperativeScalarLoop> cooperative_loops;
    std::string namespace_name;
    std::string module;
    std::vector<ClassDecl> classes;
    std::vector<ActorDecl> actors;
    std::vector<Function> functions;
    std::vector<ModuleContract> contracts;
    std::vector<TypeOnlyDecl> type_only_declarations;
    std::vector<TypeConstraintDescriptor> type_constraint_descriptors;
    std::vector<std::string> conforms;
    std::vector<NativeSumType> sum_types;
};

// Parse a constrained native subset: i64 expressions, call-scoped borrows and
// bounded multi-field i64 classes and trusted actor send/stop.
// Actors remain incompatible with wasm32. Admitted async source slices are
// restricted to trusted zero-argument main: one lifecycle get_ready/get_done
// boundary, one linear stored send Future boundary, or up to two sequential
// direct `await ActorRef.send_async(i64)` PCs on one actor. Every admitted
// suspension is recorded in Function::await_sites before validation/codegen.
Program parse_program(std::string_view source, bool experimental_owned_int = false,
                      bool experimental_rt_scalar_loop = false);

// Internal module-linking stages: syntax trees are NOT admitted for codegen.
// resolve_and_validate_program must run after all module names are resolved.
Program parse_unresolved_program(std::string_view source, bool experimental_owned_int = false,
                                 bool experimental_rt_scalar_loop = false);
void resolve_and_validate_program(Program& program);

} // namespace oreslang
