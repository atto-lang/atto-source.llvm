#include "oreslang/types/NativeScalarTypes.hpp"
#include "oreslang/types/NativeClassLayout.hpp"
#include "oreslang/types/NativeSumTypes.hpp"
#include "oreslang/frontend/ArraySignatures.hpp"
#include "oreslang/frontend/CallableSelector.hpp"
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <unordered_map>

namespace oreslang {
namespace {
enum class Kind { Int, Bool, String, Class, Shared, Array, Sum, Void, NativeBoxI64 };
// What is known about a name at compile time. `integer` is used for int only.
struct Constant {
    bool known = false;
    std::int64_t integer = 0;
};
struct Type {
    Kind kind = Kind::Int;
    std::string name;
    Constant constant{}; // set only for a `const` local; not part of the type
    bool operator==(const Type& other) const { return kind == other.kind && name == other.name; }
};
using Locals = std::unordered_map<std::string, Type>;
Type scalar(bool boolean) { return {boolean ? Kind::Bool : Kind::Int, {}}; }
Type scalar(ScalarType type) { return {type == ScalarType::String ? Kind::String : type == ScalarType::Bool ? Kind::Bool : Kind::Int, {}}; }
Type declared_field_type(const ClassField& field) {
    if (!field.shared_class.empty()) return {Kind::Shared, field.shared_class};
    if (!field.sum_type.empty()) return {Kind::Sum, field.sum_type};
    if (!field.class_name.empty()) return {Kind::Class, field.class_name};
    if (!field.int_array) return scalar(field.scalar_type);
    return {Kind::Array, !field.array_record_class.empty() ? field.array_record_class :
        field.array_element_type == ScalarType::String ? "String" : "int"};
}
Type constructor_parameter_type(const ClassDecl& cls, std::size_t index) {
    const auto* field = constructor_field(cls, index);
    return field ? declared_field_type(*field) : scalar(cls.constructor_parameter_types.empty()
        ? ScalarType::I64 : cls.constructor_parameter_types.at(index));
}
Type parameter_type(const Parameter& p) {
    if (p.int_array) return {Kind::Array, !p.array_record_class.empty() ? p.array_record_class :
        p.array_element_type == ScalarType::String ? "String" : "int"};
    if (!p.shared_class.empty()) return {Kind::Shared, p.shared_class};
    if (!p.sum_type.empty()) return {Kind::Sum, p.sum_type};
    return p.class_name.empty() ? scalar(p.scalar_type) : Type{Kind::Class, p.class_name};
}
Type result_type(const Function& fn) {
    if (!fn.return_sum.empty()) return {Kind::Sum, fn.return_sum};
    return fn.returns_void ? Type{Kind::Void, {}} : fn.return_class.empty()
        ? scalar(fn.return_type) : Type{Kind::Class, fn.return_class};
}
Type local_type(const LocalBinding& local) {
    if (local.native_box_i64) {
        if (!local.heap_owned || !local.initializer || local.assignable)
            throw std::runtime_error("malformed affine Box<int> local");
        return {Kind::NativeBoxI64, {}};
    }
    if (!local.shared_class.empty()) return {Kind::Shared, local.shared_class};
    if (!local.sum_type.empty()) return {Kind::Sum, local.sum_type};
    if (local.int_array && local.array_element_type != ScalarType::I64 &&
            local.array_element_type != ScalarType::String)
        throw std::runtime_error("unsupported native array element type");
    if (local.int_array) return {Kind::Array, !local.array_record_class.empty() ? local.array_record_class :
        local.array_element_type == ScalarType::String ? "String" : "int"};
    return local.class_name.empty() ? scalar(local.scalar_type) : Type{Kind::Class, local.class_name};
}
[[noreturn]] void fail(std::size_t offset, const std::string& detail) {
    throw std::runtime_error("native scalar type mismatch: " + detail + " at byte " + std::to_string(offset));
}
bool owns_shared_result(const Expression& expression) {
    using E = Expression::Kind;
    if (expression.kind == E::Conditional)
        return owns_shared_result(*expression.when_true) &&
               owns_shared_result(*expression.when_false);
    return expression.kind == E::Share || expression.kind == E::Take;
}
void require_shared_owner(const Expression& expression, Type target) {
    if (target.kind == Kind::Shared && !owns_shared_result(expression))
        fail(expression.offset, "Shared<T> owner requires explicit share! or take!");
}
void require(Type actual, Type expected, std::size_t offset, const std::string& detail) {
    if (!(actual == expected)) fail(offset, detail);
}
// Evaluates a `const` initializer that is made only of constants. Signed
// overflow is an error here (atto-spec compile-time-constants-v1). Calls, reads
// of `val`/`let`, and every other expression stay unknown and keep their
// run-time check.
Constant constant_value(const Expression& e, const Locals& locals, const std::string& name) {
    using E = Expression::Kind;
    const auto overflow = [&](const char* what) {
        throw std::runtime_error(std::string("E_CONST_OVERFLOW: signed integer ") + what +
            " in the initializer of const '" + name + "' at byte " + std::to_string(e.offset));
    };
    switch (e.kind) {
        case E::Integer: return {true, e.integer};
        case E::Boolean:
        case E::String: return {true, 0};
        case E::Variable: {
            const auto found = locals.find(e.name);
            return found == locals.end() ? Constant{} : found->second.constant;
        }
        case E::LogicalNot:
        case E::Cast: return e.left ? constant_value(*e.left, locals, name) : Constant{};
        case E::Negate: {
            if (!e.left) return {};
            const auto value = constant_value(*e.left, locals, name);
            if (!value.known) return {};
            if (value.integer == std::numeric_limits<std::int64_t>::min()) overflow("negate");
            return {true, -value.integer};
        }
        case E::Add:
        case E::Subtract:
        case E::Multiply: {
            if (!e.left || !e.right) return {};
            const auto a = constant_value(*e.left, locals, name);
            const auto b = constant_value(*e.right, locals, name);
            if (!a.known || !b.known) return {};
            std::int64_t result = 0;
            const bool wrapped = e.kind == E::Add ? __builtin_add_overflow(a.integer, b.integer, &result)
                : e.kind == E::Subtract ? __builtin_sub_overflow(a.integer, b.integer, &result)
                : __builtin_mul_overflow(a.integer, b.integer, &result);
            if (wrapped) overflow("arithmetic");
            return {true, result};
        }
        case E::Equal:
        case E::NotEqual:
        case E::Less:
        case E::LessEqual:
        case E::Greater:
        case E::GreaterEqual:
        case E::LogicalAnd:
        case E::LogicalOr:
        case E::LogicalXor:
            return {e.left && e.right && constant_value(*e.left, locals, name).known &&
                constant_value(*e.right, locals, name).known, 0};
        default: return {};
    }
}
Type declared_local(const LocalBinding& binding, const Locals& locals) {
    auto type = local_type(binding);
    if (binding.declared_const && binding.initializer)
        type.constant = constant_value(*binding.initializer, locals, binding.name);
    return type;
}
}
void validate_native_scalar_types(const Program& program) {
    // This API also accepts compiler-created ASTs; do not assume that a
    // caller previously ran resolve_native_sums or the text parser.
    validate_native_sum_registry(program);
    std::unordered_map<std::string, const ClassDecl*> classes;
    std::unordered_map<std::string, const Function*> functions;
    for (const auto& cls : program.classes) classes.emplace(cls.name, &cls);
    const NativeClassLayouts layouts(program);
    auto owned_result = [&](const std::string& name) { return classes.count(name) && layouts.requires_owned_result(name); };
    auto nominal_record = [&](const std::string& name) -> const ClassDecl& {
        if (!classes.count(name)) fail(0, "unknown record class '" + name + "'");
        return *classes.at(name);
    };
    auto immutable_record = [&](const std::string& name) -> const ClassDecl& {
        (void)nominal_record(name);
        for (const auto& leaf : layouts.at(name).leaves)
            if (!leaf.field->final_field || leaf.field->int_array) fail(0, "record collections require immutable scalar/String fields");
        return *classes.at(name);
    };
    // This bounded profile keeps immutable handles inside the root record
    // region. It admits fresh flat frozen values and aliases only; writable
    // objects and transfer to actor roots need independent ownership lowering.
    auto frozen_shared_payload = [&](const std::string& name, std::size_t offset) {
        if (!classes.count(name)) fail(offset, "unknown Shared<T> payload '" + name + "'");
        for (const auto& field : classes.at(name)->fields)
            if (!field.final_field || field.mutable_referent || field.int_array ||
                    !field.class_name.empty() || !field.shared_class.empty())
                fail(offset, "native Shared<T> requires a flat deeply frozen class");
    };
    for (const auto& fn : program.functions)
        functions.emplace(native_function_slot(fn.name, fn.parameters.size()), &fn);
    auto field_type = [&](Type owner, const std::string& name, std::size_t offset) -> Type {
        if (owner.kind == Kind::Array && name == "size") return scalar(false);
        if (owner.kind != Kind::Class) fail(offset, "field needs a nominal class");
        const auto cls = classes.find(owner.name);
        if (cls == classes.end()) fail(offset, "unknown class");
        for (const auto& field : cls->second->fields)
            if (field.name == name) return declared_field_type(field);
        fail(offset, "unknown class field");
    };
    std::function<Type(const Expression&, const Locals&)> expression;
    expression = [&](const Expression& e, const Locals& locals) -> Type {
        validate_native_sum_expression_shape(e);
        const auto evaluate = [&]() -> Type {
        using E = Expression::Kind;
        switch (e.kind) {
            case E::ClosedRecur:
                if (!program.actors.empty() || !program.classes.empty() ||
                    !program.cooperative_loops.empty() || !program.generators.empty() ||
                    !valid_closed_recur(e))
                    fail(e.offset, "E_VALUE_LOOP_PROFILE: closed recur requires standalone scalar code");
                return scalar(false);
            case E::SumConstruct: {
                const auto& type = native_sum(program, e.sum_type);
                const bool option = type.kind == NativeSumType::Kind::Option;
                if ((option && e.name != "Some" && e.name != "None") || (!option && e.name != "Ok" && e.name != "Err") ||
                        e.arguments.size() != (e.name == "None" ? 0u : 1u)) fail(e.offset, "sum variant/payload arity");
                if (!e.arguments.empty()) {
                    const Type payload = e.name == "Err" ? scalar(type.error_type) :
                        !type.value_sum.empty() ? Type{Kind::Sum, type.value_sum} :
                        type.value_class.empty() ? scalar(type.value_type) : Type{Kind::Class, type.value_class};
                    require(expression(*e.arguments[0], locals), payload, e.offset, "sum payload type");
                }
                return {Kind::Sum, type.name};
            }
            case E::SumAccess: {
                require(expression(*e.left, locals), {Kind::Sum, e.sum_type}, e.offset, "sum receiver type");
                const auto& type = native_sum(program, e.sum_type);
                const bool option = type.kind == NativeSumType::Kind::Option;
                const bool query = option ? e.name == "is_some" || e.name == "is_none" : e.name == "is_ok" || e.name == "is_err";
                const bool with_argument = e.name == "unwrap_or" || e.name == "expect";
                if (!type.value_sum.empty() && (e.name == "$value" || e.name == "unwrap_or"))
                    fail(e.offset, "nested sum payload access");
                if (e.name == "$value" || (e.name == "$error" && !option)) {
                    if (!e.arguments.empty()) fail(e.offset, "sum member or payload arity");
                    return scalar(e.name == "$error" ? type.error_type : type.value_type);
                }
                if ((!query && e.name != "unwrap" && e.name != "unwrap_or" && e.name != "expect") || e.arguments.size() != (with_argument ? 1u : 0u))
                    fail(e.offset, "sum member or payload arity");
                if (e.name == "expect") require(expression(*e.arguments.at(0), locals), scalar(ScalarType::String), e.offset, "expect message type");
                if (e.name == "unwrap_or") require(expression(*e.arguments.at(0), locals), scalar(type.value_type), e.offset, "sum fallback type");
                return query ? scalar(true) : !type.value_sum.empty() ? Type{Kind::Sum, type.value_sum} : type.value_class.empty() ? scalar(type.value_type) : Type{Kind::Class, type.value_class};
            }
            case E::Integer: return scalar(false);
            case E::Boolean: return scalar(true);
            case E::String: return scalar(ScalarType::String);
            case E::Console: {
                // Java renders any value; the native slice admits String, int and
                // bool and records which so codegen can format int/bool as text.
                const Type argument = expression(*e.left, locals);
                if (argument.kind == Kind::Int) e.resolved_type = ScalarType::I64;
                else if (argument.kind == Kind::Bool) e.resolved_type = ScalarType::Bool;
                else {
                    require(argument, scalar(ScalarType::String), e.offset, "stdio requires string, int or bool");
                    e.resolved_type = ScalarType::String;
                }
                for (const auto& argument : e.arguments) {
                    const auto type = expression(*argument, locals);
                    if (type.kind != Kind::Int && type.kind != Kind::Bool && type.kind != Kind::String)
                        fail(argument->offset, "stdio requires string, int or bool");
                }
                return {Kind::Void, {}};
            }
            case E::Variable: {
                const auto it = locals.find(e.name);
                if (it == locals.end()) fail(e.offset, "unbound scalar or Box name");
                if (e.native_box_read) {
                    if (it->second.kind != Kind::NativeBoxI64)
                        fail(e.offset, "Box<int>.get() requires compiler-owned Box");
                    return scalar(false);
                }
                if (it->second.kind == Kind::NativeBoxI64)
                    fail(e.offset, "ATTO_BOX_MAIN_V1_REJECT: Box<int> cannot escape as a scalar");
                return it->second;
            }
            case E::Field: {
                const auto owner = expression(*e.left, locals);
                e.string_length_access = owner.kind == Kind::String && e.name == "length";
                return e.string_length_access ? scalar(false) : field_type(owner, e.name, e.offset);
            }
            case E::Share: {
                const auto operand = expression(*e.left, locals);
                if (operand.kind == Kind::Shared) return operand;
                if (operand.kind != Kind::Class) return operand; // existing scalar sharing
                if (e.left->kind != E::RecordConstruct)
                    fail(e.offset, "native sharing of an existing unique owner requires move/freeze lowering");
                frozen_shared_payload(operand.name, e.offset);
                return {Kind::Shared, operand.name};
            }
            case E::BorrowMut: {
                const auto operand = expression(*e.left, locals);
                if (operand.kind == Kind::Shared) fail(e.offset, "Shared<T> cannot be mutably borrowed");
                return operand;
            }
            case E::Copy: {
                const auto operand = expression(*e.left, locals);
                if (operand.kind == Kind::Shared)
                    fail(e.offset, "Shared<T> aliases require share!, not copy!");
                return operand;
            }
            case E::Take: case E::Borrow:
                return expression(*e.left, locals);
            case E::DeepCopy: {
                const auto operand = expression(*e.left, locals);
                if (operand.kind != Kind::Int && operand.kind != Kind::Bool)
                    fail(e.offset, "E_COPY_GRAPH_UNPROVEN: copy!! requires an int or bool value");
                return operand;
            }
            case E::CheckedI32:
                require(expression(*e.left, locals), scalar(false), e.offset, "checked i32 requires int");
                return scalar(false);
            case E::CheckRefinement:
                if (!e.left || e.right || e.arguments.size() != 2 || !e.arguments[0] || !e.arguments[1] ||
                        e.arguments[0]->kind != E::Integer || e.arguments[1]->kind != E::Integer ||
                        e.arguments[0]->integer > e.arguments[1]->integer)
                    fail(e.offset, "invalid internal refinement bounds");
                require(expression(*e.left, locals), scalar(false), e.offset, "checked refinement requires int");
                return scalar(false);
            case E::OverflowCatch:
                if (!e.left || !e.right) fail(e.offset, "overflow catch requires two results");
                require(expression(*e.left, locals), scalar(false), e.offset, "overflow catch requires int");
                require(expression(*e.right, locals), scalar(false), e.offset, "overflow catch requires int");
                return scalar(false);
            case E::Abs:
                if (!e.left) fail(e.offset, "abs requires an operand");
                require(expression(*e.left, locals), scalar(false), e.offset, "abs requires int");
                return scalar(false);
            case E::Negate:
                require(expression(*e.left, locals), scalar(false), e.offset, "unary - requires int");
                return scalar(false);
            case E::LogicalNot:
                require(expression(*e.left, locals), scalar(true), e.offset, "! requires bool");
                return scalar(true);
            case E::Cast: {
                // Java-parity checked scalar identity cast: a static proof that the
                // operand already has the target type, never a conversion or bitcast.
                const Type target = scalar(e.cast_target);
                require(expression(*e.left, locals), target, e.offset,
                        "checked identity cast requires an operand of the target type");
                return target;
            }
            case E::Equal: case E::NotEqual: {
                auto left = expression(*e.left, locals), right = expression(*e.right, locals);
                if (e.identity_comparison) {
                    if (e.kind != E::Equal || left.kind != Kind::Shared || !(left == right))
                        fail(e.offset, "identity comparison requires matching Shared<T> types");
                    return scalar(true);
                }
                if (!(left == right) || (left.kind != Kind::Int && left.kind != Kind::Bool && left.kind != Kind::String)) fail(e.offset, "equality operand types");
                return scalar(true);
            }
            case E::Less: case E::LessEqual: case E::Greater: case E::GreaterEqual:
                require(expression(*e.left, locals), scalar(false), e.offset, "ordered comparison requires int");
                require(expression(*e.right, locals), scalar(false), e.offset, "ordered comparison requires int");
                return scalar(true);
            case E::LogicalAnd: case E::LogicalOr: case E::LogicalXor:
                require(expression(*e.left, locals), scalar(true), e.offset, "logical operator requires bool");
                require(expression(*e.right, locals), scalar(true), e.offset, "logical operator requires bool");
                return scalar(true);
            case E::Conditional: {
                if (e.condition) require(expression(*e.condition, locals), scalar(true), e.offset, "conditional needs bool");
                else {
                    auto lhs = expression(*e.condition_lhs, locals), rhs = expression(*e.condition_rhs, locals);
                    require(lhs, rhs, e.offset, "conditional equality types");
                }
                auto lhs = expression(*e.when_true, locals), rhs = expression(*e.when_false, locals);
                require(lhs, rhs, e.offset, "conditional arm types");
                return lhs;
            }
            case E::Add: {
                auto left = expression(*e.left, locals), right = expression(*e.right, locals);
                require(left, right, e.offset, "addition operand types");
                if (left.kind != Kind::Int && left.kind != Kind::String) fail(e.offset, "addition requires int or string");
                return left;
            }
            case E::BitXor: {
                // atto-spec ch.16 (owner decision 2026-12-26): infix ^^ is
                // exclusive or on two bools and bitwise XOR on two ints.
                const auto left = expression(*e.left, locals), right = expression(*e.right, locals);
                if (left.kind == Kind::Bool || right.kind == Kind::Bool) {
                    if (!e.infix_caret) fail(e.offset, kIntegerOnlyXor);
                    if (left.kind != right.kind) fail(e.offset, kMixedCaret);
                    return scalar(true);
                }
                require(left, scalar(false), e.offset, "arithmetic requires int");
                require(right, scalar(false), e.offset, "arithmetic requires int");
                return scalar(false);
            }
            case E::Subtract: case E::Multiply: case E::Divide: case E::DivideQuantity: case E::Remainder: case E::Modulo: case E::BitAnd: case E::BitOr:
            case E::ShiftLeft: case E::ShiftRight: case E::ShiftUnsignedRight:
                require(expression(*e.left, locals), scalar(false), e.offset, "arithmetic requires int");
                require(expression(*e.right, locals), scalar(false), e.offset, "arithmetic requires int");
                return scalar(false);
            case E::ArrayCall: {
                const auto owner = expression(*e.left, locals);
                if (e.name == "to_string") {
                    if (!e.arguments.empty() ||
                            (owner.kind != Kind::String && owner.kind != Kind::Int && owner.kind != Kind::Bool))
                        fail(e.offset, "native to_string requires int, bool or String");
                    return scalar(ScalarType::String);
                }
                // The parser admits String.contains_literal(String) as a pure,
                // checked scalar call that reuses the ArrayCall node; type it
                // here as bool instead of treating the String as an array.
                if ((e.name == "contains_literal" || e.name == "starts_with") && owner.kind != Kind::Array) {
                    const std::string operation = "String." + e.name;
                    require(owner, scalar(ScalarType::String), e.offset, operation + " requires a String receiver");
                    if (e.arguments.size() != 1)
                        fail(e.offset, operation + " requires exactly one String argument");
                    require(expression(*e.arguments[0], locals), scalar(ScalarType::String),
                            e.arguments[0]->offset, operation + " requires a String needle");
                    return scalar(true);
                }
                if (e.name == "replace_literal" && owner.kind != Kind::Array) {
                    const auto text = scalar(ScalarType::String);
                    require(owner, text, e.offset, "String.replace_literal requires a String receiver");
                    if (e.arguments.size() != 2)
                        fail(e.offset, "String.replace_literal requires two String arguments");
                    for (const auto& argument : e.arguments)
                        require(expression(*argument, locals), text, argument->offset,
                            "String.replace_literal requires String arguments");
                    return text;
                }
                // String.split_literal(String) yields one owned Array<String>.
                if (e.name == "split_literal" && owner.kind != Kind::Array) {
                    require(owner, scalar(ScalarType::String), e.offset,
                            "String.split_literal requires a String receiver");
                    if (e.arguments.size() != 1)
                        fail(e.offset, "String.split_literal requires exactly one String delimiter");
                    require(expression(*e.arguments[0], locals), scalar(ScalarType::String),
                            e.arguments[0]->offset, "String.split_literal requires a String delimiter");
                    return Type{Kind::Array, "String"};
                }
                if (owner.kind != Kind::Array) fail(e.offset, "array receiver");
                if (e.name == array_signatures::kAddCodepoints) {
                    if (owner.name != "int" || e.arguments.size() != 1) fail(e.offset, "codepoints destination");
                    require(expression(*e.arguments[0], locals), scalar(ScalarType::String),
                            e.offset, "codepoints requires a String receiver");
                    return scalar(false);
                }
                const Type element = owner.name == "String" ? scalar(ScalarType::String) : owner.name == "int" ? scalar(false)
                    : Type{Kind::Class, nominal_record(owner.name).name};
                if (element.kind == Kind::Class && owned_result(element.name)) {
                    if (e.name == "get" && e.indexed_projection && e.array_element_loan) {
                        if (e.arguments.size() != 1)
                            fail(e.offset, "array element loan requires one checked index");
                    } else {
                        if (e.name != "add" || e.arguments.size() != 1 ||
                                (e.arguments.front()->kind != E::RecordConstruct &&
                                 e.arguments.front()->kind != E::Call &&
                                 e.arguments.front()->kind != E::SumAccess &&
                                 e.arguments.front()->kind != E::Take))
                            fail(e.offset, "owning array requires a checked element loan or explicit owner append");
                        e.arguments.front()->owned_array_element = true;
                        e.owned_array_element = true;
                    }
                }
                for (std::size_t i = 0; i < e.arguments.size(); ++i) {
                    const bool index = (e.name == "get" || e.name == "get_copy" ||
                        e.name == "set" || e.name == "reserve") && i == 0;
                    if (!index && element.kind == Kind::Class &&
                            e.arguments[i]->kind != E::RecordConstruct &&
                            e.arguments[i]->kind != E::Call && e.arguments[i]->kind != E::Conditional &&
                            !(e.name == "add" && (e.arguments[i]->kind == E::Take || e.arguments[i]->kind == E::SumAccess)) &&
                            !(e.arguments[i]->kind == E::ArrayCall && e.arguments[i]->name == "get"))
                        fail(e.offset, "record arrays require a new immutable record or existing array element");
                    require(expression(*e.arguments[i], locals), index ? scalar(false) : element,
                            e.arguments[i]->offset, index ? "array index requires int" : "array element type mismatch");
                }
                if (e.name == "get_copy") {
                    if (owner.name != "int" || e.sum_type != "Option<int>" ||
                        e.arguments.size() != 1)
                        fail(e.offset, "Array.get_copy requires exact Copy<int> and tagged Option<int>");
                    return {Kind::Sum, "Option<int>"};
                }
                return e.name == "get" ? element : scalar(false);
            }
            case E::ArrayConstruct:
                if ((!e.array_literal && !e.arguments.empty()) || e.left || e.right || e.name.empty())
                    fail(e.offset, "invalid fresh Array<T> expression");
                if (e.name != "int" && e.name != "String") (void)nominal_record(e.name);
                if (e.array_literal) {
                    const Type element = e.name == "int" ? scalar(false) : e.name == "String" ?
                        scalar(ScalarType::String) : Type{Kind::Class, immutable_record(e.name).name};
                    for (const auto& item : e.arguments)
                        require(expression(*item, locals), element, item->offset, "Array.of element type mismatch");
                }
                return {Kind::Array, e.name};
            case E::RecordConstruct: {
                const bool owning = owned_result(e.name);
                const auto& cls = owning ? *classes.at(e.name) : immutable_record(e.name);
                if (e.struct_literal) fail(e.offset, "E_UNSUPPORTED: a struct value is not supported here");
                if (e.arguments.size() != cls.constructor_parameters.size()) fail(e.offset, "record constructor argument arity mismatch");
                for (std::size_t i = 0; i < e.arguments.size(); ++i) {
                    const auto expected = constructor_parameter_type(cls, i);
                    require(expression(*e.arguments[i], locals), expected, e.offset, "record constructor argument type mismatch");
                    require_shared_owner(*e.arguments[i], expected);
                }
                return {Kind::Class, cls.name};
            }
            case E::Call: {
                const auto& fn = *functions.at(native_function_slot(e.name, e.arguments.size()));
                std::size_t positional = 0;
                for (std::size_t i = 0; i < e.arguments.size(); ++i) {
                    std::size_t slot = positional++;
                    if (!e.argument_names.empty() && !e.argument_names[i].empty()) {
                        slot = 0;
                        while (slot < fn.parameters.size() && fn.parameters[slot].name != e.argument_names[i]) ++slot;
                    }
                    const auto& formal = fn.parameters.at(slot);
                    const auto expected = parameter_type(formal);
                    require(expression(*e.arguments[i], locals), expected,
                            e.arguments[i]->offset, "argument bool/int/nominal type differs from parameter");
                    if (formal.mode == Parameter::Mode::Value)
                        require_shared_owner(*e.arguments[i], expected);
                }
                return result_type(fn);
            }
        }
        fail(e.offset, "unsupported expression");
        };
        const Type result = evaluate();
        // Preserve the admitted operand type for lowering. Handles are i64 at
        // the ABI boundary, so codegen must never infer String equality from
        // their physical representation or from syntax alone.
        // An access names its receiver's type here, even when it yields a nested sum.
        if (result.kind == Kind::Sum && e.kind != Expression::Kind::SumAccess) e.sum_type = result.name;
        if (result.kind == Kind::String) e.resolved_type = ScalarType::String;
        else if (result.kind == Kind::Bool) e.resolved_type = ScalarType::Bool;
        else if (result.kind == Kind::Int) e.resolved_type = ScalarType::I64;
        else if (result.kind == Kind::Class) e.resolved_class = result.name;
        return result;
    };
    auto compare = [&](const Expression& lhs, const Expression& rhs, const Locals& locals) {
        const auto left = expression(lhs, locals), right = expression(rhs, locals);
        if ((left.kind != Kind::Int && left.kind != Kind::Bool) || !(left == right))
            fail(lhs.offset, "legacy equality operands must have matching int or bool types");
    };
    // Constructor slots currently have explicit int types. Bool literals can
    // initialize bool fields; integer bit patterns cannot become boolean storage.
    for (const auto& cls : program.classes) {
        for (const auto& field : cls.fields) {
            if (!field.array_record_class.empty()) (void)nominal_record(field.array_record_class);
            if (!field.sum_type.empty() && !native_sum(program, field.sum_type).value_class.empty())
                fail(0, "nominal sum class field requires affine payload field cleanup");
            if (!field.shared_class.empty()) {
                frozen_shared_payload(field.shared_class, 0);
                if (!field.final_field || field.mutable_referent)
                    fail(0, "Shared<T> field must be fixed and readonly");
            }
        }
        Locals parameters;
        if (!cls.constructor_parameter_types.empty() && cls.constructor_parameter_types.size() != cls.constructor_parameters.size())
            throw std::runtime_error("native constructor type/parameter arity mismatch");
        for (std::size_t i = 0; i < cls.constructor_parameters.size(); ++i)
            parameters.emplace(cls.constructor_parameters[i], constructor_parameter_type(cls, i));
        for (const auto& field : cls.fields)
            if (field.initializer_expression)
                require(expression(*field.initializer_expression, parameters), declared_field_type(field),
                        field.initializer_expression->offset, "class field initializer type");
    }
    std::function<void(const Function&, Locals)> function;
    function = [&](const Function& fn, Locals locals) {
        if (!fn.return_class.empty() && !owned_result(fn.return_class)) (void)immutable_record(fn.return_class);
        for (const auto& parameter : fn.parameters) {
            if (parameter.int_array) {
                if (parameter.mode == Parameter::Mode::Value || !parameter.class_name.empty())
                    fail(fn.offset, "array formal requires a checked reference mode");
                if (!parameter.array_record_class.empty()) (void)nominal_record(parameter.array_record_class);
            }
            if (!parameter.shared_class.empty()) {
                frozen_shared_payload(parameter.shared_class, fn.offset);
                if (parameter.mode == Parameter::Mode::BorrowMut)
                    fail(fn.offset, "Shared<T> cannot be mutably borrowed");
            }
            locals.emplace(parameter.name, parameter_type(parameter));
        }
        for (const auto& binding : fn.locals) {
            if (!binding.shared_class.empty()) {
                frozen_shared_payload(binding.shared_class, binding.offset);
                if (binding.assignable || binding.owner_mutable)
                    fail(binding.offset, "native Shared<T> requires a fixed readonly local");
            }
            if (binding.record_view && !binding.projected_array_loan) {
                if (owned_result(binding.class_name)) {
                    std::function<bool(const Expression&)> owning_call_tree = [&](const Expression& e) {
                        return e.kind == Expression::Kind::Call ||
                            (e.kind == Expression::Kind::SumAccess && !e.nominal_sum_payload.empty()) ||
                            (e.kind == Expression::Kind::Conditional && owning_call_tree(*e.when_true) && owning_call_tree(*e.when_false));
                    };
                    if (!binding.initializer || !owning_call_tree(*binding.initializer))
                        fail(binding.offset, "owning class result requires a named call binding");
                } else (void)immutable_record(binding.class_name);
            }
            if (!binding.array_record_class.empty()) (void)nominal_record(binding.array_record_class);
            if (binding.initializer) {
                const bool discarded_effect = binding.name.rfind("$effect", 0) == 0 &&
                    binding.initializer->kind == Expression::Kind::Console;
                require(expression(*binding.initializer, locals), binding.native_box_i64
                        ? scalar(false)
                        : discarded_effect ? Type{Kind::Void, {}} : local_type(binding),
                        binding.offset, "local initializer type");
                require_shared_owner(*binding.initializer, local_type(binding));
            }
            for (std::size_t i = 0; i < binding.constructor_arguments.size(); ++i) {
                const auto& cls = *classes.at(binding.class_name);
                const auto& arg = binding.constructor_arguments[i];
                const auto expected = constructor_parameter_type(cls, i);
                require(expression(*arg, locals), expected, arg->offset, "constructor parameter type mismatch");
                require_shared_owner(*arg, expected);
            }
            locals.emplace(binding.name, declared_local(binding, locals));
        }
        if (fn.scalar_while)
            require(locals.at(fn.scalar_while->counter), scalar(false), fn.offset, "loop counter requires int");
        std::function<void(const std::vector<Statement>&, Locals&)> statements;
        statements = [&](const std::vector<Statement>& items, Locals& scope) {
            for (const auto& item : items) {
                validate_native_sum_statement_shape(item);
                if (item.kind == Statement::Kind::UsingTelemetrySpan) {
                    // Compiler-owned AOT tracing token is not a scalar,
                    // class, field receiver or guest-visible local. Recurse
                    // through its lexical body under a child type scope
                    // without inventing a type for the opaque alias. Other
                    // admission passes enforce nonescape and affine safety.
                    Locals body = scope;
                    statements(item.then_statements, body);
                } else if (item.kind == Statement::Kind::ForIndex) {
                    require(expression(*item.branch_local->initializer, scope), scalar(false), item.offset, "index initializer requires int");
                    Locals body = scope; body.emplace(item.branch_local->name, scalar(false));
                    require(expression(*item.condition, body), scalar(true), item.offset, "index condition requires bool");
                    require(expression(*item.loop_step, body), scalar(false), item.offset, "index update requires int");
                    statements(item.then_statements, body);
                } else if (item.kind == Statement::Kind::Return) {
                    if (item.expression) require(expression(*item.expression, scope), result_type(fn), item.offset, "structured return type");
                    else if (!fn.returns_void) fail(item.offset, "non-void structured return requires value");
                } else if (item.kind == Statement::Kind::Throw) {
                    if (item.expression) require(expression(*item.expression, scope), scalar(ScalarType::String), item.offset, "throw message requires String");
                } else if (item.kind == Statement::Kind::ForEach) {
                    const auto source = expression(*item.expression, scope);
                    if (source.kind != Kind::Array) fail(item.offset, "for-of requires an array");
                    const auto& iterator = *item.branch_local;
                    const Type element = source.name == "String" ? scalar(ScalarType::String) : source.name == "int" ? scalar(false)
                        : Type{Kind::Class, nominal_record(source.name).name};
                    if (element.kind == Kind::Class && !iterator.array_iteration_loan)
                        fail(item.offset, "for-of nominal element requires a readonly iteration loan");
                    require(local_type(iterator), element, item.offset, "for-of element annotation");
                    Locals body = scope; body.emplace(iterator.name, element);
                    statements(item.then_statements, body);
                } else if (item.kind == Statement::Kind::ScopedLocal) {
                    const auto& binding = *item.branch_local;
                    if (!binding.sum_type.empty() && !native_sum(program, binding.sum_type).value_class.empty())
                        fail(binding.offset, "scoped nominal sum requires lexical affine payload cleanup");
                    if (!binding.shared_class.empty()) {
                        frozen_shared_payload(binding.shared_class, binding.offset);
                        if (binding.assignable || binding.owner_mutable)
                            fail(binding.offset, "native Shared<T> requires a fixed readonly local");
                    }
                    if (binding.explicit_factory_take) {
                        if (binding.assignable || !binding.record_view || !owned_result(binding.class_name) ||
                                !binding.initializer || binding.initializer->kind != Expression::Kind::Call)
                            fail(binding.offset, "E_ORDERED_OWNER_PROFILE: requires a direct class result");
                    } else if (binding.projected_array_loan) {
                        if (!binding.initializer || !binding.initializer->left ||
                                !binding.initializer->left->indexed_projection ||
                                !binding.initializer->left->array_element_loan)
                            fail(binding.offset, "scoped projected loan requires a typed array element");
                    } else if (binding.move_class || binding.named_class_loan) {
                        // The ownership pass proves the source owner and its class.
                    } else if (!binding.class_name.empty()) {
                        if (owned_result(binding.class_name)) {
                            const bool factory = binding.initializer &&
                                (binding.initializer->kind == Expression::Kind::Call ||
                                 (binding.initializer->kind == Expression::Kind::SumAccess && !binding.initializer->nominal_sum_payload.empty()));
                            const bool flat_constructor = binding.initializer &&
                                !layouts.at(binding.class_name).owns_arrays &&
                                layouts.at(binding.class_name).subobjects.empty() &&
                                binding.initializer->kind == Expression::Kind::RecordConstruct;
                            if (!factory && !flat_constructor)
                                fail(binding.offset, "scoped owned class result requires a typed factory or fresh flat constructor");
                        } else (void)immutable_record(binding.class_name);
                    }
                    if (!binding.array_record_class.empty()) (void)nominal_record(binding.array_record_class);
                    if (binding.initializer) {
                        const auto expected = local_type(binding);
                        require(expression(*binding.initializer, scope), expected, binding.offset, "branch local initializer");
                        require_shared_owner(*binding.initializer, expected);
                    }
                    scope.emplace(binding.name, declared_local(binding, scope));
                } else if (item.kind == Statement::Kind::Conditional) {
                    if (item.condition) require(expression(*item.condition, scope), scalar(true), item.offset, "condition requires bool");
                    else compare(*item.condition_lhs, *item.condition_rhs, scope);
                    Locals yes = scope, no = scope;
                    statements(item.then_statements, yes); statements(item.else_statements, no);
                } else if (item.kind == Statement::Kind::ArrayCommitFilled) {
                    require(expression(*item.array_commit_length, scope), scalar(false), item.offset, "array length requires int");
                    for (const auto& arg : item.array_commit_values)
                        require(expression(*arg, scope), scalar(false), arg->offset, "Array<int> fill requires int");
                } else if (item.kind == Statement::Kind::ScalarWrite) {
                    require(expression(*item.expression, scope), scope.at(item.receiver), item.offset, "scalar assignment type");
                } else if (!item.receiver.empty()) {
                    require(expression(*item.expression, scope), field_type(scope.at(item.receiver), item.field, item.offset),
                            item.offset, "field assignment type");
                } else if (item.expression) expression(*item.expression, scope);
            }
        };
        statements(fn.statements, locals); statements(fn.caught_throw_defers, locals);
        if (fn.caught_throw_value)
            require(expression(*fn.caught_throw_value, locals), scalar(false), fn.offset, "throw payload requires int");
        if (!fn.catch_binding.empty()) locals.emplace(fn.catch_binding, scalar(false));
        const Type result = result_type(fn);
        for (const auto& guard : fn.early_returns) {
            if (guard.condition) require(expression(*guard.condition, locals), scalar(true), guard.offset, "guard requires bool");
            else compare(*guard.lhs, *guard.rhs, locals);
            require(expression(*guard.result, locals), result, guard.offset, "guarded return type");
        }
        for (const auto& write : fn.actor_field_writes) {
            require(expression(*write.expression, locals), scalar(false), write.offset,
                    write.binds_local ? "actor local requires int" : "actor field requires int");
            if (write.binds_local) locals.emplace(write.field, scalar(false));
        }
        if (fn.result) require(expression(*fn.result, locals), result, fn.offset, "return type");
        for (const auto& send : fn.actor_sends)
            require(expression(*send.payload, locals), scalar(false), send.offset, "actor message requires int");
    };
    for (const auto& fn : program.functions) {
        if (fn.name == "main" && (fn.return_type != ScalarType::I64 || !fn.return_class.empty() || !fn.return_sum.empty())) fail(fn.offset, "OS entrypoint requires int or void");
        function(fn, {});
    }
    for (const auto& actor : program.actors) {
        Locals fields;
        for (const auto& field : actor.fields) {
            require(expression(*field.initializer, fields), scalar(false), field.offset, "actor initializer requires int");
            fields.emplace(field.name, scalar(false));
        }
        auto check_header = [&](const ActorHttpHeaderWrite& header) {
            require(expression(*header.name, fields), scalar(ScalarType::String),
                    header.name->offset, "HTTP response header name requires String");
            require(expression(*header.value, fields), scalar(ScalarType::String),
                    header.value->offset, "HTTP response header value requires String");
        };
        if (actor.sealed_state) {
            std::function<void(const ActorStateAction&)> check_action = [&](const ActorStateAction& action) {
                require(expression(*action.expression, fields),
                        scalar(action.kind == ActorStateAction::Kind::Conditional),
                        action.offset, "sealed actor state action type");
                for (const auto& child : action.then_actions) check_action(child);
                for (const auto& child : action.else_actions) check_action(child);
            };
            for (const auto& step : actor.http_steps) {
                switch (step.kind) {
                    case ActorHttpStep::Kind::Claim:
                        fields.emplace(native_http_method_slot, scalar(ScalarType::String));
                        fields.emplace(native_http_target_slot, scalar(ScalarType::String));
                        break;
                    case ActorHttpStep::Kind::Body:
                        fields.emplace(actor.http_body_binding, scalar(ScalarType::String));
                        break;
                    case ActorHttpStep::Kind::Guard: {
                        const auto& guard = actor.state_guards.at(step.operand);
                        for (const auto& action : guard.actions) check_action(action);
                        if (guard.result) {
                            require(expression(*guard.result, fields), scalar(false),
                                    guard.result->offset, "sealed actor state guard result requires int");
                            fields.emplace(guard.result_binding, scalar(false));
                        }
                        break;
                    }
                    case ActorHttpStep::Kind::Header:
                        check_header(actor.http_header_writes.at(step.operand)); break;
                    case ActorHttpStep::Kind::Sleep:
                        break;
                }
            }
        } else {
            if (actor.claims_http_exchange) {
                fields.emplace(native_http_method_slot, scalar(ScalarType::String));
                fields.emplace(native_http_target_slot, scalar(ScalarType::String));
            }
            if (!actor.http_body_binding.empty())
                fields.emplace(actor.http_body_binding, scalar(ScalarType::String));
            for (const auto& header : actor.http_header_writes) check_header(header);
        }
        if (actor.http_response) {
            const auto& response = *actor.http_response;
            require(expression(*response.status, fields), scalar(ScalarType::I64),
                    response.status->offset, "HTTP response status requires int");
            require(expression(*response.content_type, fields), scalar(ScalarType::String),
                    response.content_type->offset, "HTTP response content type requires String");
            require(expression(*response.body, fields), scalar(ScalarType::String),
                    response.body->offset, "HTTP response body requires String");
        }
        if (actor.on_start) function(*actor.on_start, fields);
        function(actor.on_message, std::move(fields));
    }
}
}
