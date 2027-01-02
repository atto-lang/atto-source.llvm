#include "oreslang/frontend/MethodResolver.hpp"
#include "oreslang/frontend/ArraySignatures.hpp"
#include "oreslang/frontend/AstNames.hpp"
#include "oreslang/frontend/CallableSelector.hpp"
#include "oreslang/types/NativeClassLayout.hpp"
#include <functional>
#include <algorithm>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace oreslang {
namespace {

bool is_self(const std::unique_ptr<Expression>& e) {
    return e && e->kind == Expression::Kind::Variable && e->name == "self";
}

bool writes_self(const std::vector<Statement>& body) {
    return std::any_of(body.begin(), body.end(), [](const Statement& s) {
        return s.receiver == "self" || writes_self(s.then_statements) || writes_self(s.else_statements);
    });
}

/**
 * Gives every method that does not spell its receiver a writable one when its
 * body writes to the object, directly or through another method of the class.
 * This only adds a duty for the caller. A receiver written `self` stays
 * read-only, and the ownership pass still checks every write.
 */
void infer_writing_receivers(Program& program) {
    std::unordered_map<std::string, std::vector<Function*>> callers; // by called slot
    std::vector<std::string> work;
    const auto slot = [](const Function& fn) {
        return native_function_slot(fn.name, fn.parameters.size() - 1);
    };
    std::unordered_map<std::string, ClassDecl*> classes;
    for (auto& cls : program.classes) classes.emplace(cls.name, &cls);
    std::unordered_map<std::string, const Function*> functions; // by called slot
    for (const auto& fn : program.functions)
        if (fn.method_owner.empty()) functions.emplace(native_function_slot(fn.name, fn.parameters.size()), &fn);
    const auto lends_self_for_writing = [&](const Expression& e) {
        if (e.kind != Expression::Kind::Call || std::any_of(e.argument_names.begin(), e.argument_names.end(),
                [](const std::string& name) { return !name.empty(); })) return false;
        const auto found = functions.find(native_function_slot(e.name, e.arguments.size()));
        if (found == functions.end()) return false;
        for (std::size_t i = 0; i < e.arguments.size(); ++i)
            if (e.arguments[i]->kind == Expression::Kind::Borrow && is_self(e.arguments[i]->left) &&
                    found->second->parameters[i].mode == Parameter::Mode::BorrowMut)
                return true;
        return false;
    };
    const auto promote = [&](Function& fn) {
        fn.parameters.front().mode = Parameter::Mode::BorrowMut;
        work.push_back(slot(fn));
        const auto owner = classes.find(fn.method_owner);
        if (owner == classes.end()) return; // the resolver reports it
        for (auto& method : owner->second->methods)
            if (!method.static_member && method.arity + 1 == fn.parameters.size() &&
                    fn.name == fn.method_owner + "." + method.name)
                method.mutable_receiver = true;
    };
    for (auto& fn : program.functions) {
        if (fn.method_owner.empty() || fn.static_member || fn.parameters.empty()) continue;
        auto& receiver = fn.parameters.front();
        if (receiver.mode == Parameter::Mode::BorrowMut) {
            work.push_back(slot(fn));
            continue;
        }
        if (!receiver.implicit_receiver) continue;
        bool writes = writes_self(fn.statements) || writes_self(fn.caught_throw_defers);
        auto seen = [&](const Expression& e) {
            if (e.kind == Expression::Kind::BorrowMut && is_self(e.left)) writes = true;
            if (lends_self_for_writing(e)) writes = true; // borrow! self to a mut parameter
            const bool member = e.kind == Expression::Kind::ArrayCall;
            // Array.add, set and add_codepoints on a field of this object.
            if (member && e.left && e.left->kind == Expression::Kind::Field && is_self(e.left->left) &&
                    (e.name == "add" || e.name == "set" || e.name == array_signatures::kAddCodepoints))
                writes = true;
            // self.name(...), or name(...) for a method of the same class.
            if (member ? is_self(e.left) : e.kind == Expression::Kind::Call)
                callers[native_function_slot(fn.method_owner + "." + e.name, e.arguments.size())].push_back(&fn);
        };
        ast_names::visit(fn, seen);
        if (writes) promote(fn);
    }
    while (!work.empty()) {
        const auto found = callers.find(work.back());
        work.pop_back();
        if (found == callers.end()) continue;
        for (auto* caller : found->second)
            if (caller->parameters.front().mode != Parameter::Mode::BorrowMut) promote(*caller);
    }
}

/**
 * What `borrow!` passes to a parameter that holds a value of its own. A
 * `Shared<T> x` parameter drops one count of a frozen object, so the call passes
 * a new count, exactly as `share!` does. A copyable value is read.
 */
void settle_lent_values(Program& program) {
    std::unordered_map<std::string, const Function*> functions;
    for (const auto& fn : program.functions)
        functions.emplace(native_function_slot(fn.name, fn.parameters.size()), &fn);
    auto seen = [&](const Expression& call) {
        if (call.kind != Expression::Kind::Call) return;
        const auto target = functions.find(native_function_slot(call.name, call.arguments.size()));
        if (target == functions.end()) return;
        const auto& formals = target->second->parameters;
        for (std::size_t i = 0; i < call.arguments.size(); ++i) {
            const auto label = i < call.argument_names.size() ? call.argument_names[i] : std::string{};
            const auto formal = label.empty() ? formals.begin() + static_cast<std::ptrdiff_t>(i)
                : std::find_if(formals.begin(), formals.end(),
                      [&](const Parameter& candidate) { return candidate.name == label; });
            auto& argument = *call.arguments[i];
            if (formal == formals.end() || formal->mode != Parameter::Mode::Value ||
                    argument.kind != Expression::Kind::Borrow)
                continue;
            if (!formal->shared_class.empty()) {
                argument.kind = Expression::Kind::Share;
            } else if (formal->class_name.empty() && formal->generic_type.empty() &&
                    formal->structural_contract.empty() && !formal->int_array && argument.left &&
                    (argument.left->kind == Expression::Kind::Variable ||
                     argument.left->kind == Expression::Kind::Field)) {
                const auto place = std::move(argument.left);
                argument = std::move(*place);
            }
        }
    };
    for (const auto& fn : program.functions) ast_names::visit(fn, seen);
}

} // namespace

void resolve_native_methods(Program& program) {
    infer_writing_receivers(program);
    std::unordered_map<std::string, const ClassDecl*> classes;
    const NativeClassLayouts layouts(program);
    for (const auto& cls : program.classes) {
        if (!classes.emplace(cls.name, &cls).second)
            throw std::runtime_error("duplicate compiler-owned nominal class identity");
        // Linked/generated IR is not trusted to preserve parser uniqueness:
        // validate every method slot, including slots that have no callers.
        std::unordered_set<std::string> seen_slots;
        for (const auto& method : cls.methods)
            if (!seen_slots.insert(native_function_slot(method.static_member ? native_static_member_name(cls.name, method.name) : method.name, method.arity)).second)
                throw std::runtime_error("duplicate compiler-owned native method slot");
    }
    // A mut or rebind formal whose body takes or returns the value owns it, so
    // every call has to transfer. Any other body only uses it: a call may lend.
    for (auto& fn : program.functions)
        for (auto& formal : fn.parameters)
            if (formal.receives_owner && !formal.takes_owner && ast_names::gives_away(fn, formal.name)) {
                formal.takes_owner = true;
                formal.mode = Parameter::Mode::Value;
            }
    std::unordered_map<std::string, const Function*> functions;
    for (const auto& fn : program.functions)
        functions.emplace(native_function_slot(fn.name, fn.parameters.size()), &fn);
    auto scalar_to_string = [&](Expression& expr) {
        if (expr.kind != Expression::Kind::Call || expr.name != "to_string" ||
                expr.arguments.size() != 1 || functions.count(native_function_slot(expr.name, 1)))
            return false;
        if (std::any_of(expr.argument_names.begin(), expr.argument_names.end(),
                        [](const std::string& name) { return !name.empty(); }))
            throw std::runtime_error("native to_string requires one positional argument");
        expr.kind = Expression::Kind::ArrayCall;
        expr.left = std::move(expr.arguments.front());
        expr.arguments.clear(); expr.argument_names.clear();
        return true;
    };
    auto infer_class_result = [&](LocalBinding& binding) {
        if (!binding.inferred_scalar || !binding.initializer ||
                binding.initializer->kind != Expression::Kind::Call) return;
        const auto& call = *binding.initializer;
        const auto target = functions.find(native_function_slot(call.name, call.arguments.size()));
        if (target == functions.end() || target->second->return_class.empty()) return;
        binding.class_name = target->second->return_class;
        binding.inferred_scalar = false;
        binding.record_view = true;
        binding.owner_mutable = binding.owner_mutable || binding.inferred_val_referent;
    };
    // Validate the bidirectional method-declaration/function-body link before
    // giving any lowered Function compiler-owned receiver authority. Matching
    // a class name and a parameter literally named 'self' is insufficient:
    // malformed or linked IR must not impersonate an undeclared private method.
    std::unordered_set<std::string> backed_method_slots;
    for (auto& fn : program.functions) {
        if (fn.static_member && fn.method_owner.empty())
            throw std::runtime_error("static member has no nominal owner");
        if (!fn.method_owner.empty()) {
            const auto owner = classes.find(fn.method_owner);
            if (owner == classes.end()) throw std::runtime_error("invalid compiler-owned method owner");
            const auto& cls = *owner->second;
            if (!fn.static_member && (fn.parameters.empty() || fn.parameters.front().name != "self" ||
                    (fn.parameters.front().mode != Parameter::Mode::Borrow &&
                     fn.parameters.front().mode != Parameter::Mode::BorrowMut) ||
                    fn.parameters.front().class_name != fn.method_owner))
                throw std::runtime_error("invalid compiler-owned method receiver");
            const auto source_arity = fn.parameters.size() - (fn.static_member ? 0 : 1);
            const ClassMethod* declared = nullptr;
            for (const auto& candidate : cls.methods) {
                const auto symbol = candidate.static_member ? native_static_member_name(cls.name, candidate.name)
                    : cls.name + "." + candidate.name;
                if (candidate.static_member != fn.static_member || symbol != fn.name || candidate.arity != source_arity)
                    continue;
                if (declared) throw std::runtime_error("duplicate compiler-owned native method slot");
                declared = &candidate;
            }
            if (!declared)
                throw std::runtime_error("compiler-owned native method body has no declared slot");
            if (declared->public_member != fn.exported ||
                    (!fn.static_member && declared->mutable_receiver != (fn.parameters.front().mode == Parameter::Mode::BorrowMut)))
                throw std::runtime_error("compiler-owned native method signature/visibility mismatch");
            if (!backed_method_slots.insert(native_function_slot(fn.name, source_arity)).second)
                throw std::runtime_error("duplicate compiler-owned native method body");
            fn.native_internal = true;
        }
    }
    for (const auto& cls : program.classes)
        for (const auto& declared : cls.methods) {
            const auto symbol = declared.static_member ? native_static_member_name(cls.name, declared.name)
                : cls.name + "." + declared.name;
            if (!backed_method_slots.count(native_function_slot(symbol, declared.arity)))
                throw std::runtime_error("declared compiler-owned native method has no body");
        }
    for (auto& fn : program.functions) {
        std::unordered_map<std::string, std::string> owners;
        std::unordered_map<std::string, const LocalBinding*> arrays;
        std::unordered_map<std::string, const Parameter*> array_parameters;
        for (const auto& parameter : fn.parameters)
            if (parameter.int_array) array_parameters.emplace(parameter.name, &parameter);
        for (const auto& parameter : fn.parameters)
            if (!parameter.class_name.empty()) owners.emplace(parameter.name, parameter.class_name);
        // A binding becomes visible after its initializer and constructor arguments.
        // Structured branch locals are added when their declaration is visited
        // and revoked at the lexical scope boundary, never precollected from
        // sibling or future branches. Native local callable values remain
        // unsupported: a shadowed method name fails closed.
        std::unordered_set<std::string> shadowed;
        for (const auto& parameter : fn.parameters) shadowed.insert(parameter.name);
        std::function<std::string(const Expression&)> nominal = [&](const Expression& expr) -> std::string {
            if (expr.kind == Expression::Kind::Variable) return owners.count(expr.name) ? owners.at(expr.name) : std::string{};
            if (expr.kind == Expression::Kind::Call) {
                const auto target = functions.find(native_function_slot(expr.name, expr.arguments.size()));
                return target == functions.end() ? std::string{} : target->second->return_class;
            }
            if (expr.kind == Expression::Kind::SumAccess && !expr.nominal_sum_payload.empty() &&
                    expr.name == "unwrap")
                return expr.nominal_sum_payload;
            if (expr.kind == Expression::Kind::ArrayCall && expr.name == "get" && expr.left) {
                const auto& array = *expr.left;
                if (array.kind == Expression::Kind::Variable && arrays.count(array.name))
                    return arrays.at(array.name)->array_record_class;
                if (array.kind == Expression::Kind::Variable && array_parameters.count(array.name))
                    return array_parameters.at(array.name)->array_record_class;
                if (array.kind == Expression::Kind::Field && array.left) {
                    const auto parent = nominal(*array.left);
                    if (!parent.empty() && classes.count(parent))
                        for (const auto& field : classes.at(parent)->fields)
                            if (field.name == array.name && field.int_array) return field.array_record_class;
                }
                return {};
            }
            if (expr.kind != Expression::Kind::Field || !expr.left) return {};
            const auto parent = nominal(*expr.left);
            if (parent.empty() || !classes.count(parent)) return {};
            for (const auto& field : classes.at(parent)->fields) if (field.name == expr.name) return field.class_name;
            return {};
        };
        std::function<void(Expression*)> expression = [&](Expression* expr) {
            if (!expr) return;
            expression(expr->left.get()); expression(expr->right.get());
            expression(expr->condition.get()); expression(expr->condition_lhs.get()); expression(expr->condition_rhs.get());
            expression(expr->when_true.get()); expression(expr->when_false.get());
            for (auto& arg : expr->arguments) expression(arg.get());
            if (expr->kind == Expression::Kind::ArrayCall && expr->name == "get")
                expr->resolved_class = nominal(*expr);
            if (expr->kind == Expression::Kind::Field && expr->left &&
                    expr->left->kind == Expression::Kind::ArrayCall && expr->left->name == "get" &&
                    !expr->left->resolved_class.empty()) {
                const auto& cls = *classes.at(expr->left->resolved_class);
                auto field = std::find_if(cls.fields.begin(), cls.fields.end(),
                    [&](const ClassField& candidate) { return candidate.name == expr->name; });
                if (field == cls.fields.end() || field->int_array || !field->class_name.empty() ||
                        !field->shared_class.empty() || !field->sum_type.empty())
                    throw std::runtime_error("native element field projection requires a scalar or String leaf");
                if (!field->public_member && fn.method_owner != cls.name)
                    throw std::runtime_error("private array element field is not accessible");
                expr->resolved_type = field->scalar_type;
                expr->array_element_field_read = true;
                expr->left->indexed_projection = true; // checked read-only get projection
                expr->left->array_element_loan = true;
            }
            if (expr->kind == Expression::Kind::Field && expr->left &&
                    expr->left->kind == Expression::Kind::Call) {
                const auto result = nominal(*expr->left);
                if (!result.empty()) {
                    const auto& cls = *classes.at(result);
                    auto field = std::find_if(cls.fields.begin(), cls.fields.end(),
                        [&](const ClassField& candidate) { return candidate.name == expr->name; });
                    if (field == cls.fields.end() || field->int_array || !field->class_name.empty() ||
                            !field->shared_class.empty() || !field->sum_type.empty())
                        throw std::runtime_error("temporary record field read requires a scalar leaf");
                    if (!field->public_member && fn.method_owner != result)
                        throw std::runtime_error("private temporary record field is not accessible");
                    expr->left->resolved_class = result;
                    expr->resolved_type = field->scalar_type;
                    expr->temporary_record_field_read = true;
                }
            }
            if (!shadowed.count(expr->name) && scalar_to_string(*expr)) return;
            // Recheck prequalified calls in linked IR, including a second
            // resolver pass on previously lowered methods.
            if (expr->kind == Expression::Kind::Call) {
                const auto dot = expr->name.rfind('.');
                if (dot != std::string::npos && classes.count(expr->name.substr(0, dot))) {
                    const auto& owner = *classes.at(expr->name.substr(0, dot));
                    const auto member = expr->name.substr(dot + 1);
                    for (const auto& slot : owner.methods) {
                        if (slot.static_member) {
                            if (expr->name != native_static_member_name(owner.name, slot.name) || slot.arity != expr->arguments.size()) continue;
                            if (!slot.public_member && fn.method_owner != owner.name)
                                throw std::runtime_error("private static member is not accessible");
                            return;
                        }
                        if (slot.name != member || expr->arguments.empty() ||
                                slot.arity != expr->arguments.size() - 1) continue;
                        if (!slot.public_member && fn.method_owner != owner.name)
                            throw std::runtime_error("private instance method is not accessible");
                        const auto& loan = expr->arguments.front();
                        if (!loan || !loan->left || nominal(*loan->left) != owner.name ||
                                loan->kind != (slot.mutable_receiver ? Expression::Kind::BorrowMut : Expression::Kind::Borrow))
                            throw std::runtime_error("invalid prequalified method receiver");
                        return;
                    }
                    throw std::runtime_error("invalid prequalified method slot");
                }
            }
            if (expr->kind == Expression::Kind::Call && !fn.method_owner.empty()) {
                const auto cls = classes.find(fn.method_owner);
                if (cls == classes.end())
                    throw std::runtime_error("unknown lexical self class");
                bool has_method_family = false;
                const ClassMethod* implicit = nullptr;
                for (const auto& candidate : cls->second->methods) {
                    if (candidate.static_member || candidate.name != expr->name) continue;
                    has_method_family = true;
                    if (candidate.arity != expr->arguments.size()) continue;
                    if (implicit)
                        throw std::runtime_error("ambiguous compiler-owned native implicit method slot");
                    implicit = &candidate;
                }
                if (has_method_family) {
                    if (shadowed.count(expr->name))
                        throw std::runtime_error("unqualified method call is shadowed by a lexical name; use self." + expr->name);
                    if (!implicit)
                        throw std::runtime_error("unknown method or wrong implicit call arity '" + expr->name + "'");
                    // A lexical method family wins over same-named free functions,
                    // even when their arity matches. This must not fall through
                    // after a wrong-arity self call. Select before virtual dispatch.
                    // Reuse the explicit receiver resolver and its checked
                    // Borrow/BorrowMut insertion. Nothing reaches codegen via
                    // a dynamic string lookup or a forged receiver capability.
                    if (fn.static_member) throw std::runtime_error("implicit instance method requires a receiver");
                    auto self_ref = std::make_unique<Expression>();
                    self_ref->kind = Expression::Kind::Variable;
                    self_ref->name = "self";
                    self_ref->offset = expr->offset;
                    expr->left = std::move(self_ref);
                    expr->kind = Expression::Kind::ArrayCall;
                }
            }
            if (expr->kind != Expression::Kind::ArrayCall || !expr->left) return;
            const auto owner = nominal(*expr->left);
            if (owner.empty() && expr->left->kind == Expression::Kind::Variable &&
                    !shadowed.count(expr->left->name)) {
                const auto type = classes.find(expr->left->name);
                if (type != classes.end()) {
                    const ClassMethod* method = nullptr;
                    for (const auto& candidate : type->second->methods) {
                        if (!candidate.static_member || candidate.name != expr->name ||
                                candidate.arity != expr->arguments.size()) continue;
                        if (method) throw std::runtime_error("ambiguous native static member slot");
                        method = &candidate;
                    }
                    if (!method) throw std::runtime_error("unknown static member or wrong explicit call arity '" + expr->name + "'");
                    if (!method->public_member && fn.method_owner != type->first)
                        throw std::runtime_error("private static member is not accessible");
                    expr->kind = Expression::Kind::Call;
                    expr->name = native_static_member_name(type->first, method->name);
                    expr->left.reset();
                    return;
                }
            }
            if (owner.empty()) return; // array receiver validates separately
            auto cls = classes.find(owner);
            if (cls == classes.end()) throw std::runtime_error("unknown instance method class");
            const ClassMethod* method = nullptr;
            for (const auto& candidate : cls->second->methods) {
                if (candidate.static_member || candidate.name != expr->name || candidate.arity != expr->arguments.size()) continue;
                // The frontend normally rejects duplicate slots. Recheck linked IR:
                // never pick the last slot by declaration order or silently
                // delegate a statically typed method call to runtime lookup.
                if (method) throw std::runtime_error("ambiguous compiler-owned native method slot");
                method = &candidate;
            }
            if (!method) throw std::runtime_error("unknown method or wrong explicit call arity '" + expr->name + "'");
            if (!method->public_member && fn.method_owner != cls->first)
                throw std::runtime_error("private instance method is not accessible");
            if (expr->left->kind == Expression::Kind::ArrayCall && expr->left->name == "get" &&
                    !expr->left->indexed_projection) {
                if (method->mutable_receiver)
                    throw std::runtime_error("mutable array method receiver requires explicit bracket projection");
                expr->left->indexed_projection = true;
            }
            auto loan = std::make_unique<Expression>();
            loan->kind = method->mutable_receiver ? Expression::Kind::BorrowMut : Expression::Kind::Borrow;
            loan->offset = expr->offset; loan->left = std::move(expr->left);
            expr->kind = Expression::Kind::Call;
            expr->name = cls->first + "." + method->name;
            if (!expr->argument_names.empty()) expr->argument_names.insert(expr->argument_names.begin(), "");
            expr->arguments.insert(expr->arguments.begin(), std::move(loan));
        };
        // Structured arms carry their own lexical environments. A ScopedLocal
        // declaration remains active for subsequent statements in *that* arm;
        // it must not leak to the sibling arm or to its parent continuation.
        // Snapshot before visiting the arm, not after inserting its locals.
        auto infer_element_loan = [&](LocalBinding& local) {
            if (!local.initializer || local.assignable) return;
            auto& initial = *local.initializer;
            if (initial.kind == Expression::Kind::ArrayCall && initial.name == "get") {
                const auto element = nominal(initial);
                if (!element.empty() && layouts.requires_owned_result(element) &&
                        (local.inferred_scalar || local.class_name == element)) {
                    auto projection = std::move(local.initializer);
                    projection->indexed_projection = true;
                    projection->array_element_loan = true;
                    local.initializer = std::make_unique<Expression>();
                    local.initializer->kind = Expression::Kind::Borrow;
                    local.initializer->offset = projection->offset;
                    local.initializer->left = std::move(projection);
                }
            }
            auto& loan = *local.initializer;
            if ((loan.kind != Expression::Kind::Borrow && loan.kind != Expression::Kind::BorrowMut) ||
                    !loan.left || !loan.left->indexed_projection) return;
            const auto element = nominal(*loan.left);
            if (element.empty() || (!local.class_name.empty() && local.class_name != element))
                throw std::runtime_error("native lexical array element loan requires a matching nominal element");
            local.class_name = element;
            local.inferred_scalar = false;
            local.projected_array_loan = true;
            local.owner_mutable = loan.kind == Expression::Kind::BorrowMut;
            local.record_view = !local.owner_mutable;
            loan.left->resolved_class = element;
            loan.left->array_element_loan = true;
        };
        // `val v = borrow! c` names the class c for reading, or for writing
        // with `borrow! mut`. The ownership pass decides how long it lasts.
        auto infer_class_loan = [&](LocalBinding& local) {
            if (!local.initializer || local.projected_array_loan) return;
            const auto& loan = *local.initializer;
            if ((loan.kind != Expression::Kind::Borrow && loan.kind != Expression::Kind::BorrowMut) ||
                    !loan.left || loan.left->kind != Expression::Kind::Variable) return;
            const auto referent = nominal(*loan.left);
            if (referent.empty() && !local.named_class_loan) return; // not a class: decided later
            if (referent.empty() || (!local.class_name.empty() && local.class_name != referent))
                throw std::runtime_error("E_BORROW: native class loan requires an owner of the same class at byte " +
                    std::to_string(local.offset));
            if (local.assignable)
                throw std::runtime_error("native class loan requires a val or const binding at byte " +
                    std::to_string(local.offset));
            local.class_name = referent;
            local.named_class_loan = true;
            local.inferred_scalar = false;
            local.record_view = false;
            local.owner_mutable = loan.kind == Expression::Kind::BorrowMut;
        };
        std::function<void(Statement&)> statement;
        std::function<void(std::vector<Statement>&)> scoped_statements;
        scoped_statements = [&](std::vector<Statement>& body) {
            const auto outer_owners = owners;
            const auto outer_shadowed = shadowed;
            const auto outer_arrays = arrays;
            for (auto& child : body) statement(child);
            owners = outer_owners;
            shadowed = outer_shadowed;
            arrays = outer_arrays;
        };
        statement = [&](Statement& stmt) {
            if (stmt.kind == Statement::Kind::ForEach) {
                if (!stmt.branch_local || !stmt.expression) throw std::runtime_error("native foreach missing compiler-owned iterator");
                auto& iterator = *stmt.branch_local;
                const auto& source = *stmt.expression;
                if (source.kind == Expression::Kind::Variable && arrays.count(source.name)) {
                    const auto& array = *arrays.at(source.name);
                    iterator.class_name = array.array_record_class;
                    iterator.scalar_type = array.array_element_type;
                } else if (source.kind == Expression::Kind::Variable && array_parameters.count(source.name)) {
                    const auto& array = *array_parameters.at(source.name);
                    iterator.class_name = array.array_record_class;
                    iterator.scalar_type = array.array_element_type;
                } else if (source.kind == Expression::Kind::Field && source.left &&
                        !nominal(*source.left).empty()) {
                    const auto& cls = *classes.at(nominal(*source.left));
                    const ClassField* array = nullptr;
                    for (const auto& field : cls.fields) if (field.name == source.name && field.int_array) array = &field;
                    if (!array) throw std::runtime_error("native for-of requires a typed array field");
                    iterator.class_name = array->array_record_class;
                    iterator.scalar_type = array->array_element_type;
                } else throw std::runtime_error("native for-of requires a named lexical array or class array field");
                iterator.record_view = !iterator.class_name.empty();
                iterator.array_iteration_loan = !iterator.class_name.empty();
                expression(stmt.expression.get());
                const auto outer_owners = owners;
                const auto outer_shadowed = shadowed;
                const auto outer_arrays = arrays;
                shadowed.insert(iterator.name);
                if (!iterator.class_name.empty()) owners.insert_or_assign(iterator.name, iterator.class_name);
                else owners.erase(iterator.name);
                arrays.erase(iterator.name);
                scoped_statements(stmt.then_statements);
                owners = outer_owners;
                shadowed = outer_shadowed;
                arrays = outer_arrays;
                return;
            }
            if (stmt.kind == Statement::Kind::ForIndex) {
                if (!stmt.branch_local) throw std::runtime_error("native index loop missing compiler-owned binder");
                // Its initializer runs in the outer scope; condition, step
                // and body see the binder, but following statements do not.
                expression(stmt.branch_local->initializer.get());
                const auto outer_owners = owners;
                const auto outer_shadowed = shadowed;
                const auto outer_arrays = arrays;
                shadowed.insert(stmt.branch_local->name);
                owners.erase(stmt.branch_local->name);
                arrays.erase(stmt.branch_local->name);
                expression(stmt.condition.get());
                expression(stmt.loop_step.get());
                scoped_statements(stmt.then_statements);
                owners = outer_owners;
                shadowed = outer_shadowed;
                arrays = outer_arrays;
                return;
            }
            expression(stmt.expression.get()); expression(stmt.condition.get()); expression(stmt.condition_lhs.get()); expression(stmt.condition_rhs.get());
            expression(stmt.loop_step.get());
            expression(stmt.array_commit_length.get());
            for (auto& item : stmt.array_commit_values) expression(item.get());
            if (stmt.kind == Statement::Kind::ScopedLocal) {
                if (!stmt.branch_local)
                    throw std::runtime_error("native scoped local missing compiler-owned binding");
                auto& local = *stmt.branch_local;
                // Its initializer executes before the new name is in scope.
                expression(local.initializer.get());
                infer_class_result(local);
                infer_element_loan(local);
                infer_class_loan(local);
                for (auto& arg : local.constructor_arguments) expression(arg.get());
                shadowed.insert(local.name);
                if (local.class_name.empty()) owners.erase(local.name);
                else owners.insert_or_assign(local.name, local.class_name);
                if (local.int_array) arrays.insert_or_assign(local.name, &local);
                else arrays.erase(local.name);
                return;
            }
            if (stmt.branch_local)
                throw std::runtime_error("unsupported native statement with compiler-owned branch binding");
            // Both arms start from the same outer state. Any nested local in
            // the first arm is revoked before checking the second arm.
            scoped_statements(stmt.then_statements);
            scoped_statements(stmt.else_statements);
        };
        for (auto& local : fn.locals) {
            expression(local.initializer.get());
            for (auto& arg : local.constructor_arguments) expression(arg.get());
            infer_class_result(local);
            infer_element_loan(local);
            infer_class_loan(local);
            shadowed.insert(local.name);
            if (!local.class_name.empty()) owners.insert_or_assign(local.name, local.class_name);
            else owners.erase(local.name);
            if (local.int_array) arrays.insert_or_assign(local.name, &local);
            else arrays.erase(local.name);
        }
        for (auto& item : fn.statements) statement(item);
        for (auto& item : fn.caught_throw_defers) statement(item);
        for (auto& guard : fn.early_returns) { expression(guard.condition.get()); expression(guard.lhs.get()); expression(guard.rhs.get()); expression(guard.result.get()); }
        for (auto& send : fn.actor_sends) expression(send.payload.get());
        for (auto& write : fn.actor_field_writes) expression(write.expression.get());
        expression(fn.caught_throw_value.get()); expression(fn.result.get());
    }
    std::function<void(Expression*)> actor_expression = [&](Expression* expr) {
        if (!expr) return;
        actor_expression(expr->left.get()); actor_expression(expr->right.get());
        actor_expression(expr->condition.get()); actor_expression(expr->condition_lhs.get());
        actor_expression(expr->condition_rhs.get());
        actor_expression(expr->when_true.get()); actor_expression(expr->when_false.get());
        for (auto& arg : expr->arguments) actor_expression(arg.get());
        scalar_to_string(*expr);
    };
    std::function<void(ActorStateAction&)> actor_action = [&](ActorStateAction& action) {
        actor_expression(action.expression.get());
        for (auto& child : action.then_actions) actor_action(child);
        for (auto& child : action.else_actions) actor_action(child);
    };
    for (auto& actor : program.actors) {
        for (auto& guard : actor.state_guards) {
            for (auto& action : guard.actions) actor_action(action);
            actor_expression(guard.result.get());
        }
        for (auto& header : actor.http_header_writes) {
            actor_expression(header.name.get());
            actor_expression(header.value.get());
        }
        if (actor.http_response) {
            actor_expression(actor.http_response->status.get());
            actor_expression(actor.http_response->content_type.get());
            actor_expression(actor.http_response->body.get());
        }
    }
    settle_lent_values(program);
}
}
