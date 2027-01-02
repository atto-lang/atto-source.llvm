#include "oreslang/types/NativeNumericErrorAbi.hpp"
#include "oreslang/types/ActorSendOrder.hpp"
#include "oreslang/backend/LlvmCodegen.hpp"
#include "oreslang/backend/CLibraryNames.hpp"
#include "oreslang/frontend/ArraySignatures.hpp"
#include "oreslang/backend/VerifiedScalarPromotionV1.hpp"
#include "oreslang/backend/IndexVerifiedLlvmCfgV1.hpp"
#include "oreslang/backend/IndexCfgReceiptBudgetV1.hpp"
#include "oreslang/backend/ContinuationCheckpointGraphV1.hpp"
#include "oreslang/backend/PointerIntCodegen.hpp"
#include "oreslang/backend/NativeFlatClasses.hpp"
#include "oreslang/types/NativeSumTypes.hpp"
#include "oreslang/frontend/CallableSelector.hpp"
#include "oreslang/frontend/CoveragePlanV1.hpp"
#include "oreslang/runtime/SourceCooperationQuantum.h"
#include "oreslang/frontend/NativeScalarSpecialization.hpp"
#include "oreslang/runtime/TargetAbi.hpp"
#include "oreslang/runtime/SourceContinuation.h"
#include "oreslang/runtime/SourceActorBootstrap.h"
#include "oreslang/runtime/NativeSourceHttpSupervisorV1.h"
#include "oreslang/runtime/SourceCooperationQuantum.h"
#include "oreslang/runtime/OresIsolateAbi.h"
#include "oreslang/runtime/SourceIdentityV1.hpp"
#include "oreslang/types/NativeGuestCallGraphGate.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvm/Config/llvm-config.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IRBuilder.h"
#include "oreslang/backend/LlvmCompat.hpp"
#include "oreslang/backend/AttoActorCodeImageV1.hpp"
#include "oreslang/backend/NativeActorPanicContainmentV1.hpp"
#include "oreslang/backend/NativePendingCleanupV1.hpp"
#include "oreslang/backend/NativeRecordRoundsV1.hpp"
#include "oreslang/backend/CoverageProbesV1.hpp"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Type.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"
#if LLVM_VERSION_MAJOR >= 21
#include "llvm/TargetParser/Triple.h"
#endif

namespace oreslang {

// Guest identifiers exclude $, so native selector suffixes cannot alias source names.
namespace {

template <typename Map>
const typename Map::mapped_type& require_native_entry(const Map& map,
        const std::string& key, const char* context) {
    const auto found = map.find(key);
    if (found == map.end())
        throw std::out_of_range(std::string("native lowering missing ") + context + " for '" + key + "'");
    return found->second;
}

std::string field_key(const std::string& receiver, const std::string& field) {
    return receiver + "." + field;
}

// Owned i64 parameters receive stack slots so the only permitted loans can
// pass their addresses through the call ABI. Borrowed inputs already hold
// caller-owned slot pointers: passing them to nested borrowed parameters is
// a checked, call-scoped reborrow with no new allocation. Neither address
// can escape as a result:
// native functions return only i64, and the ownership pass restricts rt borrow
// to nonescaping call arguments.
struct ActorRegionFieldLowering {
    llvm::Value* owner_offset_slot = nullptr;
    std::uint32_t byte_offset = 0;
};

struct RegionMoveLowering {
    llvm::Value* region = nullptr;
    llvm::FunctionCallee read;
    llvm::FunctionCallee drop;
    const std::unordered_map<std::string, llvm::Value*>* live_flags = nullptr;
    llvm::Value* array_region = nullptr;
    llvm::FunctionCallee array_add, array_get, array_set, array_length;
    const std::unordered_set<std::string>* array_names = nullptr;
    const std::unordered_set<std::string>* array_fields = nullptr;
    llvm::BasicBlock* resource_failure = nullptr;
    // Compiler-owned error tag survives every owner-drop and region close.
    // Values exactly match OresNativeIntArrayStatus; not a guest Result yet.
    llvm::Value* array_failure_status = nullptr;
    const std::unordered_map<std::string, llvm::Value*>* owned_failure_handles = nullptr;
    const std::unordered_map<std::string, const ClassDecl*>* record_classes = nullptr;
    const std::unordered_map<std::string, std::uint64_t>* record_schemas = nullptr;
    llvm::FunctionCallee record_new, record_get, record_check;
    const std::unordered_map<std::string, llvm::Value*>* class_array_regions = nullptr;
    const std::unordered_map<std::string, std::vector<std::size_t>>* class_array_parameters = nullptr;
    const std::unordered_map<std::string, bool>* owning_results = nullptr;
    llvm::Value* result_destination = nullptr;
    llvm::Value* result_region = nullptr;
    const NativeClassLayouts* layouts = nullptr;
    // clear() lowers to the capacity-preserving ABI entry, never to
    // drop+new. Declared last so existing aggregate initialisers are stable.
    llvm::FunctionCallee array_clear;
    // reserve(capacity) is the only shape that can make later pushes
    // allocation-free; it lowers to the failure-atomic checked reservation.
    llvm::FunctionCallee array_reserve;
    const Program* sum_program = nullptr;
    llvm::FunctionCallee sum_check;
    const std::unordered_map<std::string, ActorRegionFieldLowering>* actor_region_fields = nullptr;
    llvm::FunctionCallee actor_region_read_i64;
    // Compiler-frozen scalar direct targets, never a runtime selector table.
    const NativeI64DispatchImage* frozen_scalar_dispatch = nullptr;
    const std::unordered_map<std::string, llvm::Function*>* frozen_scalar_callees = nullptr;
    const std::unordered_map<std::string, std::string>* frozen_scalar_symbols = nullptr;
    // Set only when some function replaces an array of a lent object: the
    // caller's cleanup copies of those handles are reread after each call.
    const std::unordered_map<std::string, llvm::Value*>* lent_array_shadows = nullptr;
    // Source-owned Box<int> identifiers remain non-Copy even though the
    // native owned region stores their values as opaque generation tokens.
    const std::unordered_set<std::string>* native_box_names = nullptr;
    bool hosted_trap_arithmetic = false;
    llvm::BasicBlock* checked_failure = nullptr;
    bool checked_division = false; // checked_failure also takes a failed division
    const std::unordered_map<std::string, llvm::Value*>* iterator_item_tags = nullptr;
    const std::unordered_set<std::string>* status_results = nullptr; // callees that report a failed allocation
    std::function<llvm::Value*(const Expression&, llvm::Value*, llvm::Value*)> add_owned_element;
    std::function<llvm::Value*(const Expression&, const NativeSumType&)> pack_nominal_sum;
    const std::unordered_map<std::string, const NativeSumType*>* nominal_sum_owners = nullptr;
    std::function<llvm::Value*(const Expression&)> borrow_array_literal;
    llvm::FunctionCallee array_drop;
    struct TemporaryClassLoan {
        llvm::Value* slot;
        std::vector<llvm::Value*> array_shadows;
    };
    std::function<TemporaryClassLoan(const Expression&)> borrow_temporary_class;
    native_record_rounds_v1::Facts* record_facts = nullptr;
    // Present only for the qualified scalar-recursive module. No owned
    // resources, critical regions, suspension, FFI or actor effects occur
    // on this fast failure path until a cleanup-safe frame ABI exists.
    llvm::GlobalVariable* guest_frame_exhausted = nullptr;
    llvm::BasicBlock* guest_frame_failed_return = nullptr;
    // The program's functions, for evaluating calls inside an overflow catch.
    const std::vector<Function>* catch_callees = nullptr;
};

llvm::Value* receiver_array_region(const Expression& receiver, const RegionMoveLowering* moves) {
    if (receiver.kind == Expression::Kind::Variable && moves->class_array_regions) {
        const auto found = moves->class_array_regions->find(receiver.name);
        if (found != moves->class_array_regions->end()) return found->second;
    }
    if (receiver.kind == Expression::Kind::Field && receiver.left &&
            moves->class_array_regions)
        return require_native_entry(*moves->class_array_regions, native_place_key(*receiver.left), "array receiver region");
    return moves->array_region;
}

// Only a lexical named array or a checked descendant array place is legal.
// The type/ownership pass must already have certified this receiver.
llvm::Value* array_handle_address(const Expression& receiver,
                                   const std::unordered_map<std::string, llvm::Value*>& storage,
                                   const std::unordered_map<std::string, llvm::Value*>& fields,
                                   const RegionMoveLowering* moves) {
    if (!moves) throw std::runtime_error("native Array<int> operation lacks region");
    if (receiver.kind == Expression::Kind::Variable && moves->array_names &&
            moves->array_names->count(receiver.name))
        return require_native_entry(storage, receiver.name, "array receiver storage");
    if (receiver.kind == Expression::Kind::Field && receiver.left &&
            moves->array_fields) {
        const std::string key = native_place_key(receiver);
        if (moves->array_fields->count(key)) return require_native_entry(fields, key, "array field storage");
    }
    throw std::runtime_error("native Array<int> receiver is not an owned place");
}

llvm::Value* checked_sum_tag(llvm::IRBuilder<>& builder, llvm::Type* i64, llvm::Value* handle,
                            std::uint64_t schema, std::size_t fields, llvm::FunctionCallee check, llvm::FunctionCallee get) {
    auto* function = builder.GetInsertBlock()->getParent();
    auto* schema_ok = llvm::BasicBlock::Create(builder.getContext(), "sum.schema.valid", function);
    auto* tag_ok = llvm::BasicBlock::Create(builder.getContext(), "sum.tag.valid", function);
    auto* invalid = llvm::BasicBlock::Create(builder.getContext(), "sum.invalid", function);
    auto* status = builder.CreateCall(check, {handle, llvm::ConstantInt::get(i64, schema), llvm::ConstantInt::get(i64, fields)});
    builder.CreateCondBr(builder.CreateICmpEQ(status, llvm::ConstantInt::get(i64, 0)), schema_ok, invalid);
    builder.SetInsertPoint(invalid);
    auto panic = function->getParent()->getOrInsertFunction("abort", llvm::FunctionType::get(builder.getVoidTy(), false));
    builder.CreateCall(panic); builder.CreateUnreachable();
    builder.SetInsertPoint(schema_ok);
    auto* tag = builder.CreateCall(get, {handle, llvm::ConstantInt::get(i64, schema), llvm::ConstantInt::get(i64, 0)});
    builder.CreateCondBr(builder.CreateICmpULE(tag, llvm::ConstantInt::get(i64, 1)), tag_ok, invalid);
    builder.SetInsertPoint(tag_ok); return tag;
}

llvm::AllocaInst* entry_alloca(llvm::IRBuilder<>& builder, llvm::Type* type, llvm::Value* count = nullptr, const llvm::Twine& name = "") {
    auto& entry = builder.GetInsertBlock()->getParent()->getEntryBlock();
    llvm::IRBuilder<> slots(&entry, entry.begin());
    return slots.CreateAlloca(type, count, name);
}

// Console output is queued for the string region's writer thread, and a trap or
// abort ends the process before that thread has written it. Drain the queue
// ahead of every one in the finished module, so no lowering has to know whether
// the program prints. Only synchronous guests may use the string region, so
// the trapping thread always owns it; the call does nothing once it is closed.
void drain_console_before_exits(llvm::Module& module) {
    std::vector<llvm::CallInst*> exits;
    for (auto& function : module)
        for (auto& block : function)
            for (auto& instruction : block)
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction))
                    if (const auto* target = call->getCalledFunction();
                            target && (target->getIntrinsicID() == llvm::Intrinsic::trap ||
                                target->getName() == "abort" ||
                                target->getName() == "oreslang_int_array_unhandled_resource_failure"))
                        exits.push_back(call);
    if (exits.empty()) return;
    auto flush = module.getOrInsertFunction("ores_string_panic_flush",
        llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()), false));
    for (auto* exit : exits) llvm::IRBuilder<>(exit).CreateCall(flush);
}

// Both operands are already lowered, so exclusive or always evaluates both.
llvm::Value* boolean_xor(llvm::IRBuilder<>& builder, llvm::Value* left,
                         llvm::Value* right, llvm::Type* i64) {
    llvm::Value* lb = builder.CreateICmpNE(left, llvm::ConstantInt::get(i64, 0), "xor.left.i1");
    llvm::Value* rb = builder.CreateICmpNE(right, llvm::ConstantInt::get(i64, 0), "xor.right.i1");
    return builder.CreateZExt(builder.CreateXor(lb, rb, "xor.i1"), i64, "xor.bool");
}

llvm::Value* checked_signed_arithmetic(llvm::IRBuilder<>& builder,
                                      llvm::Intrinsic::ID operation,
                                      llvm::Value* left, llvm::Value* right,
                                      const std::string& name,
                                      llvm::BasicBlock* failure = nullptr) {
    // Source int follows the shared no-wrapping i64 contract. Use defined
    // overflow intrinsics, never poison-producing nsw arithmetic. A target
    // trap is the current failure ABI; typed actor errors remain separate.
    auto* module = builder.GetInsertBlock()->getModule();
    auto* parent = builder.GetInsertBlock()->getParent();
    auto* intrinsic = native_intrinsic(*module, operation, {left->getType()});
    auto* pair = builder.CreateCall(intrinsic, {left, right}, name + ".checked");
    auto* value = builder.CreateExtractValue(pair, {0}, name + ".value");
    auto* overflow = builder.CreateExtractValue(pair, {1}, name + ".overflow");
    auto* failed = failure ? failure :
        llvm::BasicBlock::Create(builder.getContext(), name + ".trap", parent);
    auto* proceed = llvm::BasicBlock::Create(builder.getContext(), name + ".ok", parent);
    builder.CreateCondBr(overflow, failed, proceed);
    if (!failure) {
        builder.SetInsertPoint(failed);
        pending_cleanup_v1::fail_operation(builder);
    }
    builder.SetInsertPoint(proceed);
    return value;
}

// Closed trap expressions have no calls, owners or suspension. The shared
// overflow and zero-divisor edges short-circuit later operands; ordinary lowering is unchanged.
llvm::Value* lower_trapped_i64(const Expression& e, llvm::IRBuilder<>& builder,
                              llvm::Type* i64, llvm::BasicBlock* failure,
                              llvm::BasicBlock* zero_divisor,
                              const std::function<llvm::Value*(const Expression&)>& scalar_read) {
    using K = Expression::Kind;
    if (e.kind == K::Integer)
        return llvm::ConstantInt::getSigned(i64, e.integer);
    if (e.kind == K::Variable) return scalar_read(e);
    const bool negate = e.kind == K::Negate;
    const bool remainder = e.kind == K::Remainder || e.kind == K::Modulo;
    if (!negate && !remainder && e.kind != K::Add && e.kind != K::Subtract && e.kind != K::Multiply)
        throw std::runtime_error("unproved arithmetic operand in native trap");
    if (!e.left || (!negate && !e.right))
        throw std::runtime_error("incomplete native trap arithmetic");
    auto* lhs = negate ? llvm::ConstantInt::get(i64, 0)
                       : lower_trapped_i64(*e.left, builder, i64, failure, zero_divisor, scalar_read);
    auto* rhs = lower_trapped_i64(negate ? *e.left : *e.right, builder, i64, failure, zero_divisor, scalar_read);
    if (remainder) {
        auto* proceed = llvm::BasicBlock::Create(builder.getContext(), "trap.rem.ok",
            builder.GetInsertBlock()->getParent());
        builder.CreateCondBr(builder.CreateICmpEQ(rhs, llvm::ConstantInt::get(i64, 0)),
            zero_divisor, proceed);
        builder.SetInsertPoint(proceed);
        // MIN % -1 is zero, not LLVM poison. Replace -1 with 1 before srem.
        auto* safe = builder.CreateSelect(
            builder.CreateOr(
                builder.CreateICmpEQ(rhs, llvm::ConstantInt::getSigned(i64, -1)),
                builder.CreateICmpEQ(rhs, llvm::ConstantInt::get(i64, 0))),
            llvm::ConstantInt::get(i64, 1), rhs);
        auto* rem = builder.CreateSRem(lhs, safe, "trap.rem");
        if (e.kind == K::Remainder) return rem;
        // Euclidean modulo is nonnegative even for a negative/MIN divisor.
        // Neither wrapping intermediate is marked nsw/nuw.
        auto* adjusted = builder.CreateSelect(
            builder.CreateICmpSGT(rhs, llvm::ConstantInt::get(i64, 0)),
            builder.CreateAdd(rem, rhs), builder.CreateSub(rem, rhs));
        return builder.CreateSelect(
            builder.CreateICmpSLT(rem, llvm::ConstantInt::get(i64, 0)),
            adjusted, rem, "trap.mod");
    }
    const auto op = negate || e.kind == K::Subtract ? llvm::Intrinsic::ssub_with_overflow
        : e.kind == K::Multiply ? llvm::Intrinsic::smul_with_overflow
        : llvm::Intrinsic::sadd_with_overflow;
    auto* module = builder.GetInsertBlock()->getModule();
    auto* function = builder.GetInsertBlock()->getParent();
    auto* intrinsic = native_intrinsic(*module, op, {i64});
    auto* checked = builder.CreateCall(intrinsic, {lhs, rhs}, "trap.arithmetic.checked");
    auto* value = builder.CreateExtractValue(checked, {0}, "trap.arithmetic.value");
    auto* overflow = builder.CreateExtractValue(checked, {1}, "trap.arithmetic.overflow");
    auto* proceed = llvm::BasicBlock::Create(builder.getContext(), "trap.arithmetic.ok", function);
    builder.CreateCondBr(overflow, failure, proceed);
    builder.SetInsertPoint(proceed);
    return value;
}

// A function that only computes an int from int parameters: nothing to clean up
// and nothing observable, so an overflow can leave it directly.
bool overflow_catch_callee(const Function& fn) {
    return fn.result && fn.return_type == ScalarType::I64 && !fn.returns_void &&
        fn.pending_return_type_alias.empty() && fn.return_class.empty() && fn.return_sum.empty() &&
        fn.generic_parameters.empty() && !fn.foreign_import && !fn.async_source_i64 &&
        fn.method_owner.empty() && fn.c_export_u32_symbol.empty() && !fn.scalar_while &&
        !fn.bounded_actor_churn && fn.locals.empty() && fn.statements.empty() &&
        fn.early_returns.empty() && fn.actor_spawns.empty() && fn.source_tasks.empty() &&
        fn.actor_task_await_name.empty() && fn.future_pipelines.empty() &&
        fn.ready_await_actor.empty() && fn.done_await_actor.empty() &&
        fn.ready_future_name.empty() && fn.actor_sends.empty() && fn.actor_stops.empty() &&
        fn.actor_actions.empty() && fn.actor_field_writes.empty() && !fn.caught_throw_value &&
        fn.coverage_entry == kNoCoverageSite &&
        std::all_of(fn.parameters.begin(), fn.parameters.end(), [](const Parameter& p) {
            return p.mode == Parameter::Mode::Value && p.scalar_type == ScalarType::I64 &&
                p.class_name.empty() && p.generic_type.empty() && p.pending_type_alias.empty() &&
                p.sum_type.empty() && p.structural_contract.empty() && p.shared_class.empty() &&
                !p.int_array && !p.takes_owner;
        });
}

// The protected result of `try { return ...; } catch (e) { ... }`. Every checked
// step branches to `caught`. Calls are evaluated in place, so an overflow inside
// a callee also reaches the handler. Anything else is refused here: lowered as an
// ordinary call it would stop the program instead of being caught.
llvm::Value* lower_overflow_catch_value(
        const Expression& e, llvm::IRBuilder<>& builder, llvm::Type* i64,
        llvm::BasicBlock* caught, const std::vector<Function>* callees,
        const std::function<llvm::Value*(const Expression&)>& read, std::size_t& calls) {
    using K = Expression::Kind;
    const auto value = [&](const Expression& operand) {
        return lower_overflow_catch_value(operand, builder, i64, caught, callees, read, calls);
    };
    auto* zero = llvm::ConstantInt::get(i64, 0);
    if (e.kind == K::Integer) return llvm::ConstantInt::getSigned(i64, e.integer);
    if (e.kind == K::Variable || e.kind == K::Field) return read(e);
    if (e.kind == K::Negate || e.kind == K::Abs) {
        auto* operand = value(*e.left);
        auto* negated = checked_signed_arithmetic(builder,
            llvm::Intrinsic::ssub_with_overflow, zero, operand, "catch.neg", caught);
        return e.kind == K::Negate ? negated
            : builder.CreateSelect(builder.CreateICmpSLT(operand, zero), negated, operand, "catch.abs");
    }
    if (e.kind == K::Add || e.kind == K::Subtract || e.kind == K::Multiply) {
        auto* left = value(*e.left);
        auto* right = value(*e.right);
        return checked_signed_arithmetic(builder,
            e.kind == K::Add ? llvm::Intrinsic::sadd_with_overflow
                : e.kind == K::Subtract ? llvm::Intrinsic::ssub_with_overflow
                : llvm::Intrinsic::smul_with_overflow,
            left, right, "catch.arithmetic", caught);
    }
    if (e.kind != K::Call || !callees)
        throw std::runtime_error("native overflow catch supports int arithmetic and calls only");
    const auto slot = native_function_slot(e.name, e.arguments.size());
    const auto callee = std::find_if(callees->begin(), callees->end(), [&](const Function& fn) {
        return native_function_slot(fn.name, fn.parameters.size()) == slot;
    });
    if (callee == callees->end() || !overflow_catch_callee(*callee))
        throw std::runtime_error("native overflow catch can call only functions that return int arithmetic: '" +
            e.name + "'");
    if (++calls > 64)
        throw std::runtime_error("native overflow catch calls too many functions or a recursive one: '" +
            e.name + "'");
    std::unordered_map<std::string, llvm::Value*> parameters;
    for (std::size_t i = 0; i < e.arguments.size(); ++i) {
        const auto& label = i < e.argument_names.size() ? e.argument_names[i] : std::string{};
        if (!parameters.emplace(label.empty() ? callee->parameters[i].name : label,
                value(*e.arguments[i])).second)
            throw std::runtime_error("duplicate native call argument");
    }
    return lower_overflow_catch_value(*callee->result, builder, i64, caught, callees,
        [&](const Expression& name) -> llvm::Value* {
            const auto found = name.kind == K::Variable ? parameters.find(name.name) : parameters.end();
            if (found == parameters.end())
                throw std::runtime_error("native overflow catch callee reads more than its parameters");
            return found->second;
        }, calls);
}

llvm::Value* lower(const Expression& expr,
                   llvm::IRBuilder<>& builder,
                   llvm::Type* i64,
                   const std::unordered_map<std::string, llvm::Value*>& storage,
                   const std::unordered_map<std::string, llvm::Value*>& field_storage,
                   const std::unordered_map<std::string, llvm::Function*>& functions,
                   const RegionMoveLowering* moves = nullptr) {
    switch (expr.kind) {
        case Expression::Kind::Cast:
            // Scalar type pass proved exact identity. Never emit a conversion
            // or silently reinterpret an unrelated native handle.
            return lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
        case Expression::Kind::SumConstruct: {
            const auto& type = native_sum(*moves->sum_program, expr.sum_type);
            // Only the compiler-owned closed trap slice may mint this Error
            // carrier. Do not admit calls, host effects or arbitrary Error objects.
            if ((type.trap_error && !expr.trap_origin) ||
                    (expr.trap_origin && (!type.trap_error ||
                    type.kind != NativeSumType::Kind::Result ||
                    type.value_type != ScalarType::I64 || expr.name != "Ok" ||
                    expr.arguments.size() != 1 || !expr.arguments.front() ||
                    !native_trap_recoverable_integer(*expr.arguments.front()) ||
                    expr.sum_type != "Result<int,Error>")))
                throw std::runtime_error("unproved native trap AST reached LLVM codegen");
            if (expr.trap_origin && !moves->hosted_trap_arithmetic &&
                    native_trap_contains_remainder(*expr.arguments.front()))
                throw std::runtime_error("E_TRAP_REMAINDER_PROFILE_UNSUPPORTED: remainder recovery requires hosted non-actor native profile");
            if (expr.trap_origin && moves->hosted_trap_arithmetic &&
                    expr.arguments.front()->kind != Expression::Kind::Integer) {
                // Stable arithmetic Error ABI ID; still opaque to source.
                constexpr auto arithmetic_overflow_id = static_cast<std::uint32_t>(types::NativeNumericError::ArithmeticOverflow);
                constexpr auto division_by_zero_id = static_cast<std::uint32_t>(types::NativeNumericError::DivisionByZero);
                auto* function = builder.GetInsertBlock()->getParent();
                auto* failed = llvm::BasicBlock::Create(builder.getContext(),
                    "trap.arithmetic.err", function);
                auto* zero_divisor = llvm::BasicBlock::Create(builder.getContext(),
                    "trap.division.zero.err", function);
                auto* join = llvm::BasicBlock::Create(builder.getContext(),
                    "trap.arithmetic.result", function);
                // The ordinary scalar/ownership passes already checked binding
                // identity, i64 typing, move and borrow state. Independently
                // refuse lowering through a resource, iterator or boxed handle.
                const auto scalar_read = [&](const Expression& read) -> llvm::Value* {
                    if (read.kind != Expression::Kind::Variable ||
                        read.resolved_type != ScalarType::I64 || read.native_box_read ||
                        !read.resolved_class.empty() || !read.sum_type.empty() ||
                        (moves->live_flags && moves->live_flags->count(read.name)) ||
                        (moves->array_names && moves->array_names->count(read.name)) ||
                        (moves->native_box_names && moves->native_box_names->count(read.name)) ||
                        (moves->iterator_item_tags && moves->iterator_item_tags->count(read.name)) ||
                        moves->checked_failure)
                        throw std::runtime_error("E_TRAP_DYNAMIC_OPERAND_UNSUPPORTED: expected plain checked scalar slot");
                    return builder.CreateLoad(i64, require_native_entry(storage, read.name,
                        "trap scalar storage"), read.name + ".trap.read");
                };
                auto* payload = lower_trapped_i64(*expr.arguments.front(), builder, i64, failed,
                    zero_divisor, scalar_read);
                auto* success = builder.GetInsertBlock();
                builder.CreateBr(join);
                builder.SetInsertPoint(failed);
                builder.CreateBr(join);
                builder.SetInsertPoint(zero_divisor);
                builder.CreateBr(join);
                builder.SetInsertPoint(join);
                auto* tag = builder.CreatePHI(i64, 3, "trap.result.tag");
                auto* ok = builder.CreatePHI(i64, 3, "trap.result.ok");
                auto* error = builder.CreatePHI(i64, 3, "trap.result.error");
                tag->addIncoming(llvm::ConstantInt::get(i64, 0), success);
                tag->addIncoming(llvm::ConstantInt::get(i64, 1), failed);
                ok->addIncoming(payload, success);
                ok->addIncoming(llvm::ConstantInt::get(i64, 0), failed);
                error->addIncoming(llvm::ConstantInt::get(i64, 0), success);
                error->addIncoming(llvm::ConstantInt::get(i64, arithmetic_overflow_id), failed);
                tag->addIncoming(llvm::ConstantInt::get(i64, 1), zero_divisor);
                ok->addIncoming(llvm::ConstantInt::get(i64, 0), zero_divisor);
                error->addIncoming(llvm::ConstantInt::get(i64, division_by_zero_id), zero_divisor);
                auto* fields = entry_alloca(builder, i64, llvm::ConstantInt::get(i64, 3), "trap.result.fields");
                builder.CreateStore(tag, fields);
                builder.CreateStore(ok, builder.CreateGEP(i64, fields, llvm::ConstantInt::get(i64, 1)));
                builder.CreateStore(error, builder.CreateGEP(i64, fields, llvm::ConstantInt::get(i64, 2)));
                return builder.CreateCall(moves->record_new,
                    {llvm::ConstantInt::get(i64, moves->record_schemas->at(expr.sum_type)),
                     llvm::ConstantInt::get(i64, 3), fields}, "trap.result");
            }
            if (!type.value_class.empty() && (expr.name == "Some" || expr.name == "Ok")) {
                if (!moves->pack_nominal_sum)
                    throw std::runtime_error("nominal sum success construction lacks owned payload lowering");
                return moves->pack_nominal_sum(*expr.arguments.front(), type);
            }
            const bool option = type.kind == NativeSumType::Kind::Option;
            const std::size_t count = option ? 2 : 3;
            const bool error = expr.name == "Err";
            const auto tag = option ? (expr.name == "Some" ? 1 : 0) : (error ? 1 : 0);
            auto* payload = expr.arguments.empty() ? llvm::ConstantInt::get(i64, 0)
                : lower(*expr.arguments[0], builder, i64, storage, field_storage, functions, moves);
            auto* values = entry_alloca(builder, i64, llvm::ConstantInt::get(i64, count), "sum.fields");
            for (std::size_t i = 0; i < count; ++i) builder.CreateStore(llvm::ConstantInt::get(i64, 0),
                builder.CreateGEP(i64, values, llvm::ConstantInt::get(i64, i)));
            builder.CreateStore(llvm::ConstantInt::get(i64, tag), values);
            if (!expr.arguments.empty()) builder.CreateStore(payload, builder.CreateGEP(i64, values, llvm::ConstantInt::get(i64, error ? 2 : 1)));
            return builder.CreateCall(moves->record_new, {llvm::ConstantInt::get(i64, moves->record_schemas->at(expr.sum_type)),
                llvm::ConstantInt::get(i64, count), values}, "sum.value");
        }
        case Expression::Kind::SumAccess: {
            const auto& type = native_sum(*moves->sum_program, expr.sum_type);
            auto* handle = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            if (!type.value_class.empty() && (expr.name == "unwrap" || expr.name == "expect")) {
                if (!moves || !moves->layouts || !moves->record_classes)
                    throw std::runtime_error("nominal unwrap lacks typed result ownership");
                const auto& cls = *moves->record_classes->at(type.value_class);
                const bool owning = moves->layouts->requires_owned_result(cls.name);
                const bool owns_arrays = moves->layouts->at(cls.name).owns_arrays;
                if (owning && !moves->result_destination)
                    throw std::runtime_error("nominal owning unwrap requires explicit destination");
                auto* module = builder.GetInsertBlock()->getModule();
                auto* pointer = native_pointer_type(builder.getContext(), builder.getInt8Ty());
                auto* destination = owning ? moves->result_destination
                    : entry_alloca(builder, i64, llvm::ConstantInt::get(i64, cls.fields.size()), "nominal.unwrap.fields");
                llvm::Value* region = owns_arrays ? moves->result_region
                    : llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(pointer));
                if (!region) throw std::runtime_error("nominal unwrap has no destination array region");
                auto* indices = entry_alloca(builder, i64, llvm::ConstantInt::get(i64, cls.fields.size()), "nominal.unwrap.children");
                std::size_t count = 0;
                for (std::size_t k = 0; k < cls.fields.size(); ++k)
                    if (cls.fields[k].int_array)
                        builder.CreateStore(llvm::ConstantInt::get(i64, k), builder.CreateGEP(i64, indices,
                            llvm::ConstantInt::get(i64, count++)));
                auto take = module->getOrInsertFunction("ores_owned_sum_take",
                    llvm::FunctionType::get(builder.getInt32Ty(),
                        {i64,i64,i64,i64,i64,i64,pointer,pointer,i64,pointer}, false));
                auto* schema = llvm::ConstantInt::get(i64, moves->record_schemas->at(cls.name));
                const bool option = type.kind == NativeSumType::Kind::Option;
                auto* status = builder.CreateCall(take, {handle, llvm::ConstantInt::get(i64, moves->record_schemas->at(type.name)),
                    llvm::ConstantInt::get(i64, option ? 2 : 3), llvm::ConstantInt::get(i64, option ? 1 : 0), schema,
                    llvm::ConstantInt::get(i64, cls.fields.size()), region, destination,
                    llvm::ConstantInt::get(i64, count), indices}, "nominal.unwrap.status");
                auto* function = builder.GetInsertBlock()->getParent();
                auto* ok = llvm::BasicBlock::Create(builder.getContext(), "nominal.unwrap.taken", function);
                auto* denied = llvm::BasicBlock::Create(builder.getContext(), "nominal.unwrap.denied", function);
                builder.CreateCondBr(builder.CreateICmpEQ(status, builder.getInt32(0)), ok, denied);
                builder.SetInsertPoint(denied);
                if (moves->resource_failure && moves->array_failure_status) {
                    auto* resource = llvm::BasicBlock::Create(builder.getContext(), "nominal.unwrap.resource.failure", function);
                    auto* invalid = llvm::BasicBlock::Create(builder.getContext(), "nominal.unwrap.invalid", function);
                    builder.CreateCondBr(builder.CreateICmpULE(status, builder.getInt32(2)), resource, invalid);
                    builder.SetInsertPoint(resource);
                    builder.CreateStore(status, moves->array_failure_status);
                    builder.CreateBr(moves->resource_failure);
                    builder.SetInsertPoint(invalid);
                }
                auto panic = module->getOrInsertFunction("abort", llvm::FunctionType::get(builder.getVoidTy(), false));
                builder.CreateCall(panic);
                builder.CreateUnreachable();
                builder.SetInsertPoint(ok);
                if (expr.left->kind == Expression::Kind::Variable)
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0), storage.at(expr.left->name));
                if (owning) return llvm::ConstantInt::get(i64, 0);
                return builder.CreateCall(moves->record_new,
                    {schema, llvm::ConstantInt::get(i64, cls.fields.size()), destination}, "nominal.unwrap.record");
            }
            const bool expect = expr.name == "expect";
            llvm::Value* fallback = expr.arguments.empty() || expect ? nullptr : lower(*expr.arguments[0], builder, i64, storage, field_storage, functions, moves);
            const auto schema = moves->record_schemas->at(expr.sum_type);
            if (expr.name == "$value" || expr.name == "$error") // the enclosing match tested the tag
                return builder.CreateCall(moves->record_get, {handle, llvm::ConstantInt::get(i64, schema),
                    llvm::ConstantInt::get(i64, expr.name == "$error" ? 2 : 1)}, "sum.matched");
            auto* tag = checked_sum_tag(builder, i64, handle, schema, type.kind == NativeSumType::Kind::Option ? 2 : 3, moves->sum_check, moves->record_get);
            const bool option = type.kind == NativeSumType::Kind::Option;
            if (expr.name == "is_some" || expr.name == "is_none" || expr.name == "is_ok" || expr.name == "is_err") {
                const auto selected = expr.name == "is_some" || expr.name == "is_err" ? 1 : 0;
                auto* value = builder.CreateZExt(builder.CreateICmpEQ(tag, llvm::ConstantInt::get(i64, selected)), i64);
                if (!type.value_class.empty() && expr.left->kind != Expression::Kind::Variable) {
                    auto* module = builder.GetInsertBlock()->getModule();
                    auto drop = module->getOrInsertFunction("ores_owned_sum_drop",
                        llvm::FunctionType::get(builder.getInt32Ty(), {i64,i64,i64,i64}, false));
                    builder.CreateCall(drop, {handle, llvm::ConstantInt::get(i64, schema),
                        llvm::ConstantInt::get(i64, option ? 2 : 3), llvm::ConstantInt::get(i64, option ? 1 : 0)});
                }
                return value;
            }
            const auto selected = option ? 1 : 0;
            auto* function = builder.GetInsertBlock()->getParent();
            auto* present = llvm::BasicBlock::Create(builder.getContext(), "sum.payload.present", function);
            auto* absent = llvm::BasicBlock::Create(builder.getContext(), "sum.payload.absent", function);
            builder.CreateCondBr(builder.CreateICmpEQ(tag, llvm::ConstantInt::get(i64, selected)), present, absent);
            builder.SetInsertPoint(present);
            auto* value = builder.CreateCall(moves->record_get, {handle, llvm::ConstantInt::get(i64, schema), llvm::ConstantInt::get(i64, 1)});
            if (!fallback) {
                builder.SetInsertPoint(absent);
                auto flush = function->getParent()->getOrInsertFunction("ores_string_panic_flush",
                    llvm::FunctionType::get(builder.getVoidTy(), false));
                builder.CreateCall(flush);
                if (expect) {
                    // Literal message (enforced by the sum resolver) to stderr, then the
                    // same abort path as unwrap. Java appends ": <payload>"; this slice does not.
                    const std::string message = expr.arguments[0]->name + "\n";
                    auto* text = native_global_string_ptr(builder, message, "expect.message");
                    auto write = function->getParent()->getOrInsertFunction("write", llvm::FunctionType::get(
                        i64, {builder.getInt32Ty(), builder.getPtrTy(), i64}, false));
                    builder.CreateCall(write, {builder.getInt32(2), text, llvm::ConstantInt::get(i64, message.size())});
                }
                auto panic = function->getParent()->getOrInsertFunction("abort", llvm::FunctionType::get(builder.getVoidTy(), false));
                builder.CreateCall(panic); builder.CreateUnreachable(); builder.SetInsertPoint(present); return value;
            }
            auto* merge = llvm::BasicBlock::Create(builder.getContext(), "sum.fallback.merge", function);
            builder.CreateBr(merge); builder.SetInsertPoint(absent); builder.CreateBr(merge);
            builder.SetInsertPoint(merge); auto* result = builder.CreatePHI(i64, 2);
            result->addIncoming(value, present); result->addIncoming(fallback, absent); return result;
        }
        case Expression::Kind::ArrayConstruct:
            throw std::runtime_error("fresh Array<T> requires a checked owner destination");
        case Expression::Kind::RecordConstruct: {
            if (!moves || !moves->record_classes || !moves->record_schemas)
                throw std::runtime_error("record construction lacks typed root region");
            const auto& cls = *moves->record_classes->at(expr.name);
            if (moves->layouts->requires_owned_result(expr.name))
                throw std::runtime_error("owning constructor requires destination ownership");
            std::unordered_map<std::string, llvm::Value*> parameters;
            for (std::size_t i = 0; i < expr.arguments.size(); ++i) {
                const auto* original = constructor_field(moves->layouts->source(expr.name), i);
                if (original && !original->class_name.empty()) {
                    const auto& argument = *expr.arguments[i];
                    const auto& child = argument.kind == Expression::Kind::Take ? *argument.left : argument;
                    llvm::Value* record = nullptr;
                    if (child.kind != Expression::Kind::Variable) {
                        if (moves->layouts->at(original->class_name).owns_arrays) throw std::runtime_error("nested immutable record contains owned arrays");
                        record = lower(child, builder, i64, storage, field_storage, functions, moves);
                        builder.CreateCall(moves->record_check, {record, llvm::ConstantInt::get(i64, moves->record_schemas->at(original->class_name))});
                    }
                    std::size_t field_index = 0;
                    for (const auto& leaf : moves->layouts->at(original->class_name).leaves) {
                        auto* snapshot = entry_alloca(builder, i64, nullptr, "nested.record.argument");
                        llvm::Value* value = record ? static_cast<llvm::Value*>(builder.CreateCall(moves->record_get,
                            {record, llvm::ConstantInt::get(i64, moves->record_schemas->at(original->class_name)), llvm::ConstantInt::get(i64, field_index)}))
                            : builder.CreateLoad(i64, field_storage.at(field_key(child.name, leaf.path)));
                        ++field_index;
                        builder.CreateStore(value, snapshot);
                        parameters.emplace(field_key(original->name, leaf.path), snapshot);
                    }
                    continue;
                }
                auto* value = lower(*expr.arguments[i], builder, i64, storage, field_storage, functions, moves);
                auto* slot = entry_alloca(builder, i64, nullptr, "record.argument");
                builder.CreateStore(value, slot);
                parameters.emplace(cls.constructor_parameters.at(i), slot);
            }
            auto* values = entry_alloca(builder, i64, llvm::ConstantInt::get(i64, cls.fields.size()), "record.fields");
            const std::unordered_map<std::string, llvm::Value*> no_fields;
            for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                auto* value = lower(*cls.fields[i].initializer_expression, builder, i64, parameters, no_fields, functions, moves);
                builder.CreateStore(value, builder.CreateGEP(i64, values, llvm::ConstantInt::get(i64, i)));
            }
            return builder.CreateCall(moves->record_new, {
                llvm::ConstantInt::get(i64, moves->record_schemas->at(cls.name)),
                llvm::ConstantInt::get(i64, cls.fields.size()), values}, "record.handle");
        }
        case Expression::Kind::String: {
            auto* module = builder.GetInsertBlock()->getModule();
            auto* bytes = native_global_string_ptr(builder, expr.name, "string.literal");
            auto runtime = module->getOrInsertFunction("ores_string_static_literal",
                llvm::FunctionType::get(i64, {bytes->getType(), i64}, false));
            return builder.CreateCall(runtime, {bytes, llvm::ConstantInt::get(i64, expr.name.size())}, "string.handle");
        }
        case Expression::Kind::Console: {
            auto* value = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            auto* module = builder.GetInsertBlock()->getModule();
            if (expr.console_target != Expression::ConsoleTarget::Stdout) {
                if (expr.left->kind != Expression::Kind::String || !expr.arguments.empty() ||
                    (expr.name != "print" && expr.name != "println") ||
                    expr.left->name.size() > 65536 - static_cast<std::size_t>(expr.name == "println"))
                    throw std::runtime_error("E_STDIO_LITERAL: invalid native diagnostic lowering");
                auto runtime = module->getOrInsertFunction(
                    expr.console_target == Expression::ConsoleTarget::Metadata
                        ? "ores_string_print_metadata" : "ores_string_print_error",
                    llvm::FunctionType::get(i64, {i64, i64}, false));
                return builder.CreateCall(runtime, {value, llvm::ConstantInt::get(i64, expr.name == "println")}, "diagnostic.status");
            }
            if (!expr.arguments.empty() || expr.name == "log") {
                if (expr.arguments.size() > 31 ||
                        expr.console_argument_types.size() != expr.arguments.size())
                    throw std::runtime_error("native console argument types not verified");
                // Snapshot all values before formatting: evaluation order and
                // effects must not depend on the display conversion.
                std::vector<llvm::Value*> values{value};
                for (const auto& arg : expr.arguments)
                    values.push_back(lower(*arg, builder, i64, storage, field_storage, functions, moves));
                auto* slots = entry_alloca(builder, i64,
                    llvm::ConstantInt::get(i64, values.size()), "console.record.values");
                // Two bits per value; the runtime renders ints and bools itself.
                std::uint64_t kinds = 0;
                for (std::size_t i = 0; i < values.size(); ++i) {
                    const auto type = i == 0 ? expr.resolved_type : expr.console_argument_types[i - 1];
                    if (type != ScalarType::String) {
                        if (type != ScalarType::I64 && type != ScalarType::Bool)
                            throw std::runtime_error("unsupported native console scalar type");
                        kinds |= (type == ScalarType::I64 ? UINT64_C(1) : UINT64_C(2)) << (2 * i);
                    }
                    builder.CreateStore(values[i], builder.CreateGEP(i64, slots, llvm::ConstantInt::get(i64, i)));
                }
                auto record = module->getOrInsertFunction("ores_string_print_values",
                    llvm::FunctionType::get(i64, {slots->getType(), i64, i64, i64, i64}, false));
                return builder.CreateCall(record, {slots, llvm::ConstantInt::get(i64, kinds),
                    llvm::ConstantInt::get(i64, values.size()),
                    llvm::ConstantInt::get(i64, expr.name == "log"),
                    llvm::ConstantInt::get(i64, expr.name != "print")}, "console.record.status");
            }
            // The runtime renders an int or bool straight into its output queue,
            // so printing one does not create a guest string.
            auto runtime = module->getOrInsertFunction(
                expr.resolved_type == ScalarType::I64 ? "ores_string_print_i64"
                    : expr.resolved_type == ScalarType::Bool ? "ores_string_print_bool" : "ores_string_print",
                llvm::FunctionType::get(i64, {i64, i64}, false));
            return builder.CreateCall(runtime, {value, llvm::ConstantInt::get(i64, expr.name == "println")}, "console.status");
        }
        case Expression::Kind::Integer:
            return llvm::ConstantInt::getSigned(i64, expr.integer);
        case Expression::Kind::Boolean:
            return llvm::ConstantInt::get(i64, expr.boolean ? 1 : 0);
        case Expression::Kind::Variable: {
            const bool boxed = moves && moves->native_box_names &&
                moves->native_box_names->count(expr.name);
            if (expr.native_box_read != boxed)
                throw std::runtime_error(
                    "ATTO_BOX_MAIN_V1_REJECT: raw or forged Box<int> lowering");
            if (!expr.resolved_class.empty()) {
                if (!moves || !moves->record_classes || !moves->record_schemas)
                    throw std::runtime_error("record value lacks root-region provenance");
                const auto& cls = *moves->record_classes->at(expr.resolved_class);
                if (moves->layouts->requires_owned_result(expr.resolved_class)) throw std::runtime_error("owning aggregate value requires destination transfer");
                auto* values = entry_alloca(builder, i64, llvm::ConstantInt::get(i64, cls.fields.size()), "return.record.fields");
                for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                    auto* value = builder.CreateLoad(i64, field_storage.at(field_key(expr.name, cls.fields[i].name)));
                    builder.CreateStore(value, builder.CreateGEP(i64, values, llvm::ConstantInt::get(i64, i)));
                }
                return builder.CreateCall(moves->record_new, {
                    llvm::ConstantInt::get(i64, moves->record_schemas->at(cls.name)),
                    llvm::ConstantInt::get(i64, cls.fields.size()), values}, "return.record.handle");
            }
            if (moves && moves->iterator_item_tags) {
                const auto tag = moves->iterator_item_tags->find(expr.name);
                if (tag != moves->iterator_item_tags->end()) {
                    auto* present = llvm::BasicBlock::Create(builder.getContext(),
                        "iterator.item.present", builder.GetInsertBlock()->getParent());
                    builder.CreateCondBr(builder.CreateICmpEQ(builder.CreateLoad(i64, tag->second),
                        llvm::ConstantInt::get(i64, 0)), present, moves->checked_failure);
                    builder.SetInsertPoint(present);
                }
            }
            llvm::Value* stored = builder.CreateLoad(i64, require_native_entry(storage, expr.name, "variable storage"),
                expr.name + ".read");
            if (moves && moves->live_flags &&
                    moves->live_flags->count(expr.name))
                return builder.CreateCall(moves->read, {moves->region, stored},
                    expr.name + ".owned.value");
            return stored;
        }
        case Expression::Kind::Field:
            if ((expr.array_element_field_read && expr.left && expr.left->indexed_projection) ||
                    (expr.temporary_record_field_read && expr.left && expr.left->kind == Expression::Kind::Call)) {
                if (!moves || expr.left->resolved_class.empty())
                    throw std::runtime_error("native array element field lacks nominal projection authority");
                const auto& cls = *moves->record_classes->at(expr.left->resolved_class);
                auto field = std::find_if(cls.fields.begin(), cls.fields.end(),
                    [&](const ClassField& candidate) { return candidate.name == expr.name; });
                if (field == cls.fields.end() || field->int_array)
                    throw std::runtime_error("native array element field projection has no scalar leaf");
                if (expr.temporary_record_field_read && moves->layouts->requires_owned_result(cls.name)) {
                    if (!moves->borrow_temporary_class)
                        throw std::runtime_error("owned temporary scalar field lacks lexical owner lowering");
                    auto temporary = moves->borrow_temporary_class(*expr.left);
                    auto* address = builder.CreateGEP(i64, temporary.slot,
                        llvm::ConstantInt::get(i64, std::distance(cls.fields.begin(), field)));
                    auto* value = builder.CreateLoad(i64, address, "temporary.record.field");
                    for (auto shadow = temporary.array_shadows.rbegin(); shadow != temporary.array_shadows.rend(); ++shadow) {
                        auto* handle = builder.CreateLoad(i64, *shadow);
                        builder.CreateCall(moves->array_drop, {moves->array_region, handle});
                        builder.CreateStore(llvm::ConstantInt::get(i64, 0), *shadow);
                    }
                    return value;
                }
                auto* token = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
                return builder.CreateCall(moves->record_get,
                    {token, llvm::ConstantInt::get(i64, moves->record_schemas->at(cls.name)),
                     llvm::ConstantInt::get(i64, std::distance(cls.fields.begin(), field))}, "array.element.field");
            }
            if (expr.string_length_access) {
                auto runtime = builder.GetInsertBlock()->getModule()->getOrInsertFunction(
                    "ores_string_scalar_length", llvm::FunctionType::get(i64, {i64}, false));
                auto* value = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
                return builder.CreateCall(runtime, {value}, "string.scalar.length");
            }
            if (moves && moves->actor_region_fields) {
                const auto found = moves->actor_region_fields->find(native_place_key(expr));
                if (found != moves->actor_region_fields->end()) {
                    llvm::Value* owner_offset = builder.CreateLoad(
                        llvm::Type::getInt32Ty(builder.getContext()),
                        found->second.owner_offset_slot, "actor.region.offset");
                    return builder.CreateCall(moves->actor_region_read_i64,
                        {owner_offset, llvm::ConstantInt::get(
                            llvm::Type::getInt32Ty(builder.getContext()),
                            found->second.byte_offset)},
                        expr.left->name + "." + expr.name + ".actor.region.read");
                }
            }
            if (expr.name == "size" && expr.left &&
                    expr.left->kind == Expression::Kind::Field) {
                llvm::Value* handle = builder.CreateLoad(i64,
                    array_handle_address(*expr.left, storage, field_storage, moves),
                    "class.array.size.handle");
                return builder.CreateCall(moves->array_length,
                    {receiver_array_region(*expr.left, moves), handle}, "class.array.size");
            }
            if (moves && moves->array_names && expr.left &&
                    expr.left->kind == Expression::Kind::Variable &&
                    moves->array_names->count(expr.left->name)) {
                if (expr.name != "size")
                    throw std::runtime_error("native Array<int> supports only size field");
                llvm::Value* handle = builder.CreateLoad(i64,
                    storage.at(expr.left->name), expr.left->name + ".array.handle");
                return builder.CreateCall(moves->array_length,
                    {receiver_array_region(*expr.left, moves), handle}, expr.left->name + ".size");
            }
            return builder.CreateLoad(i64, field_storage.at(native_place_key(expr)),
                                      expr.left->name + "." + expr.name + ".read");
        case Expression::Kind::ArrayCall: {
            if (expr.name == "to_string") {
                auto* value = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
                if (expr.left->resolved_type == ScalarType::String) return value;
                auto runtime = builder.GetInsertBlock()->getModule()->getOrInsertFunction(
                    expr.left->resolved_type == ScalarType::Bool ? "ores_string_from_bool" : "ores_string_from_i64",
                    llvm::FunctionType::get(i64, {i64}, false));
                return builder.CreateCall(runtime, {value}, "string.convert");
            }
            if (expr.name == "contains_literal" || expr.name == "starts_with") {
                if (!expr.left || expr.arguments.size() != 1)
                    throw std::runtime_error("invalid checked String." + expr.name + " lowering");
                auto* text = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
                auto* needle = lower(*expr.arguments.front(), builder, i64, storage, field_storage, functions, moves);
                auto runtime = builder.GetInsertBlock()->getModule()->getOrInsertFunction(
                    expr.name == "starts_with" ? "ores_string_starts_with" : "ores_string_contains_literal",
                    llvm::FunctionType::get(i64, {i64, i64}, false));
                return builder.CreateCall(runtime, {text, needle}, "string." + expr.name);
            }
            if (expr.name == "replace_literal") {
                if (!expr.left || expr.arguments.size() != 2)
                    throw std::runtime_error("invalid checked String.replace_literal lowering");
                auto* text = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
                auto* needle = lower(*expr.arguments[0], builder, i64, storage, field_storage, functions, moves);
                auto* replacement = lower(*expr.arguments[1], builder, i64, storage, field_storage, functions, moves);
                auto runtime = builder.GetInsertBlock()->getModule()->getOrInsertFunction(
                    "ores_string_replace_literal",
                    llvm::FunctionType::get(i64, {i64, i64, i64}, false));
                return builder.CreateCall(runtime, {text, needle, replacement}, "string.replace.literal");
            }
            if (!expr.left)
                throw std::runtime_error("native Array<int> call has no owned receiver");
            llvm::Value* handle = builder.CreateLoad(i64,
                array_handle_address(*expr.left, storage, field_storage, moves),
                "owned.array.call.handle");
            llvm::Value* selected_region = receiver_array_region(*expr.left, moves);
            if (expr.owned_array_element) {
                if (!moves->add_owned_element || expr.name != "add" || expr.arguments.size() != 1)
                    throw std::runtime_error("owned array append lacks checked element destination");
                return moves->add_owned_element(*expr.arguments.front(), selected_region, handle);
            }
            std::vector<llvm::Value*> args;
            for (const auto& arg : expr.arguments)
                args.push_back(lower(*arg, builder, i64, storage, field_storage, functions, moves));
            if (expr.name == "get" && args.size() == 1) {
                auto* element = builder.CreateCall(moves->array_get,
                    {selected_region, handle, args[0]}, "array.get");
                if (!expr.resolved_class.empty()) moves->record_facts->handles.insert(element);
                return element;
            }
            if (expr.name == "get_copy" && args.size() == 1) {
                // Native scalar copy is checked before pointer arithmetic.
                // The C ABI validates region/handle authority even on None,
                // and writes the payload only for a present element.
                if (!moves || !moves->sum_program ||
                        expr.sum_type != "Option<int>" ||
                        native_sum(*moves->sum_program, expr.sum_type).value_type != ScalarType::I64)
                    throw std::runtime_error("unproven native Array.get_copy Option<int>");
                auto* payload_slot = entry_alloca(builder, i64,
                    llvm::ConstantInt::get(i64, 1), "array.copy.payload");
                builder.CreateStore(llvm::ConstantInt::get(i64, 0), payload_slot);
                auto* module = builder.GetInsertBlock()->getModule();
                auto checked_get = module->getOrInsertFunction(
                    "oreslang_int_array_try_get_copy",
                    llvm::FunctionType::get(builder.getInt32Ty(),
                        {selected_region->getType(), i64, i64, payload_slot->getType()}, false));
                llvm::Value* present = builder.CreateCall(checked_get,
                    {selected_region, handle, args[0], payload_slot}, "array.copy.present");
                auto* fields = entry_alloca(builder, i64,
                    llvm::ConstantInt::get(i64, 2), "array.copy.option.fields");
                builder.CreateStore(builder.CreateZExt(present, i64), fields);
                builder.CreateStore(builder.CreateLoad(i64, payload_slot),
                    builder.CreateGEP(i64, fields, llvm::ConstantInt::get(i64, 1)));
                return builder.CreateCall(moves->record_new,
                    {llvm::ConstantInt::get(i64, moves->record_schemas->at(expr.sum_type)),
                     llvm::ConstantInt::get(i64, 2), fields}, "array.get_copy.option");
            }
            const bool codepoints = expr.name == array_signatures::kAddCodepoints;
            if ((codepoints || expr.name == "add") && args.size() == 1) {
                // Both take (region, array, value) and return a status.
                llvm::FunctionCallee callee = moves->array_add;
                if (codepoints) callee = builder.GetInsertBlock()->getModule()->getOrInsertFunction(
                    "atto_string_add_codepoints", callee.getFunctionType());
                llvm::Value* status = builder.CreateCall(callee,
                    {selected_region, handle, args[0]}, "array.add.status");
                llvm::BasicBlock* proceed = llvm::BasicBlock::Create(
                    builder.getContext(), "array.add.ok", builder.GetInsertBlock()->getParent());
                llvm::BasicBlock* failed = llvm::BasicBlock::Create(
                    builder.getContext(), "array.add.error", builder.GetInsertBlock()->getParent());
                builder.CreateCondBr(builder.CreateICmpEQ(status,
                    llvm::ConstantInt::get(status->getType(), 0), "array.add.success"),
                    proceed, failed);
                builder.SetInsertPoint(failed);
                builder.CreateStore(status, moves->array_failure_status);
                builder.CreateBr(moves->resource_failure);
                builder.SetInsertPoint(proceed);
                return llvm::ConstantInt::get(i64, 0);
            }
            if (expr.name == "set" && args.size() == 2) {
                builder.CreateCall(moves->array_set,
                    {selected_region, handle, args[0], args[1]});
                return llvm::ConstantInt::get(i64, 0); // compiler-only discarded ANF effect status
            }
            if (expr.name == "clear" && args.empty()) {
                // Capacity-preserving: never a drop+new pair, which would
                // re-admit the backing buffer and break CS07.
                builder.CreateCall(moves->array_clear, {selected_region, handle});
                return llvm::ConstantInt::get(i64, 0);
            }
            if (expr.name == "reserve" && args.size() == 1) {
                // Failure-atomic: a failed reservation leaves the handle,
                // length, capacity and elements untouched, so the guest takes
                // the same checked resource-failure path as a failed append.
                llvm::Value* status = builder.CreateCall(moves->array_reserve,
                    {selected_region, handle, args[0]}, "array.reserve.status");
                llvm::BasicBlock* proceed = llvm::BasicBlock::Create(
                    builder.getContext(), "array.reserve.ok",
                    builder.GetInsertBlock()->getParent());
                llvm::BasicBlock* failed = llvm::BasicBlock::Create(
                    builder.getContext(), "array.reserve.error",
                    builder.GetInsertBlock()->getParent());
                builder.CreateCondBr(builder.CreateICmpEQ(status,
                    llvm::ConstantInt::get(status->getType(), 0),
                    "array.reserve.success"), proceed, failed);
                builder.SetInsertPoint(failed);
                builder.CreateStore(status, moves->array_failure_status);
                builder.CreateBr(moves->resource_failure);
                builder.SetInsertPoint(proceed);
                return llvm::ConstantInt::get(i64, 0);
            }
            throw std::runtime_error("unsupported Array<int> native method");
        }
        case Expression::Kind::Borrow:
        case Expression::Kind::BorrowMut: {
            if (expr.native_array_loan) {
                if (!expr.left) throw std::runtime_error("borrowed Array<T> lacks checked owner place");
                return array_handle_address(*expr.left, storage, field_storage, moves);
            }
            // The ownership pass admits checked scalar and class projections.
            // field_storage contains the actual in-place i64 address, not a
            // temporary copy: a mutable loan can write the field back.
            // Its conservatively whole-object lifetime ends with this call.
            if (expr.left && expr.left->kind == Expression::Kind::Field) {
                return expr.left->resolved_class.empty() ? field_storage.at(native_place_key(*expr.left))
                    : storage.at(native_place_key(*expr.left));
            }
            // Heap owner storage is a HANDLE, never a borrowable i64 address.
            // A shared call-scoped loan reads into a temporary scalar stack
            // slot that cannot escape this synchronous call. Mutable loans
            // require writeback and are conservatively rejected by checker.
            if (moves && moves->live_flags &&
                    moves->live_flags->count(expr.left->name)) {
                if (expr.kind == Expression::Kind::BorrowMut)
                    throw std::runtime_error("native owned-int mutable borrow needs handle-aware writeback");
                llvm::Value* handle = builder.CreateLoad(i64,
                    storage.at(expr.left->name), "borrow.owner.handle");
                llvm::Value* snapshot = builder.CreateCall(moves->read,
                    {moves->region, handle}, "borrow.owner.value");
                llvm::Value* temporary = entry_alloca(builder, i64, nullptr,
                    "borrow.owner.snapshot");
                builder.CreateStore(snapshot, temporary);
                return temporary;
            }
            return storage.at(expr.left->name);
        }
        case Expression::Kind::CheckedI32: {
            auto* value = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            auto* narrowed = builder.CreateTrunc(value, builder.getInt32Ty(), "i32.narrowed");
            auto* extended = builder.CreateSExt(narrowed, i64, "i32.extended");
            auto* module = builder.GetInsertBlock()->getModule();
            auto* parent = builder.GetInsertBlock()->getParent();
            auto* invalid = llvm::BasicBlock::Create(builder.getContext(), "i32.range.invalid", parent);
            auto* valid = llvm::BasicBlock::Create(builder.getContext(), "i32.range.valid", parent);
            builder.CreateCondBr(builder.CreateICmpEQ(value, extended), valid, invalid);
            builder.SetInsertPoint(invalid);
            pending_cleanup_v1::fail_operation(builder);
            builder.SetInsertPoint(valid);
            return extended;
        }
        case Expression::Kind::CheckRefinement: {
            auto* value = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            auto* minimum = llvm::ConstantInt::getSigned(i64, expr.arguments[0]->integer);
            auto* maximum = llvm::ConstantInt::getSigned(i64, expr.arguments[1]->integer);
            auto* below = builder.CreateICmpSLT(value, minimum, "refinement.below");
            auto* above = builder.CreateICmpSGT(value, maximum, "refinement.above");
            auto* parent = builder.GetInsertBlock()->getParent();
            auto* invalid = llvm::BasicBlock::Create(builder.getContext(), "refinement.bounds.invalid", parent);
            auto* valid = llvm::BasicBlock::Create(builder.getContext(), "refinement.bounds.valid", parent);
            builder.CreateCondBr(builder.CreateOr(below, above), invalid, valid);
            builder.SetInsertPoint(invalid);
            pending_cleanup_v1::fail_operation(builder);
            builder.SetInsertPoint(valid);
            return value;
        }
        case Expression::Kind::Negate: {
            // A nonnegative signed-i64 literal has no evaluation effects and
            // its mathematical negation is always representable. Keep this
            // narrow constant case out of the runtime checked block chain.
            // Negative literal operands (in particular INT64_MIN), variables
            // and all other expressions still use checked runtime negation.
            if (expr.left && expr.left->kind == Expression::Kind::Integer &&
                    expr.left->integer >= 0) {
                return llvm::ConstantInt::getSigned(i64, -expr.left->integer);
            }
            auto* value = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            return checked_signed_arithmetic(builder, llvm::Intrinsic::ssub_with_overflow,
                llvm::ConstantInt::get(i64, 0), value, "neg",
                moves ? moves->checked_failure : nullptr);
        }
        case Expression::Kind::Abs: {
            auto* value = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            // Evaluate the operand exactly once. Checked negation traps only
            // for INT64_MIN, exactly the value for which signed abs is not
            // representable. All other values select the original or negated
            // result without relying on host std::abs or LLVM nsw poison.
            auto* negated = checked_signed_arithmetic(
                builder, llvm::Intrinsic::ssub_with_overflow,
                llvm::ConstantInt::get(i64, 0), value, "abs.neg",
                moves ? moves->checked_failure : nullptr);
            auto* negative = builder.CreateICmpSLT(
                value, llvm::ConstantInt::get(i64, 0), "abs.negative");
            return builder.CreateSelect(negative, negated, value, "abs");
        }
        case Expression::Kind::Copy:
        case Expression::Kind::DeepCopy:
        case Expression::Kind::Share:
            return lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
        case Expression::Kind::Take: {
            if (moves && moves->nominal_sum_owners && expr.left &&
                    expr.left->kind == Expression::Kind::Variable &&
                    moves->nominal_sum_owners->count(expr.left->name)) {
                auto* slot = storage.at(expr.left->name);
                auto* value = builder.CreateLoad(i64, slot, "nominal.sum.moved");
                builder.CreateStore(llvm::ConstantInt::get(i64, 0), slot);
                return value;
            }
            // Native owned-int transfer reads the scalar before destroying
            // the old heap allocation. It then disables the exit-time drop.
            // Field takes of trivially destructible i64 stay simple loads.
            if (moves && moves->live_flags && expr.left &&
                    expr.left->kind == Expression::Kind::Variable) {
                const auto found = moves->live_flags->find(expr.left->name);
                if (found != moves->live_flags->end()) {
                    llvm::Value* value = lower(*expr.left, builder, i64,
                        storage, field_storage, functions, moves);
                    llvm::Value* handle = builder.CreateLoad(i64,
                        storage.at(expr.left->name), "take.owned.handle");
                    builder.CreateCall(moves->drop, {moves->region, handle});
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0),
                        storage.at(expr.left->name));
                    builder.CreateStore(builder.getFalse(), found->second);
                    if (moves->owned_failure_handles) {
                        const auto shadow = moves->owned_failure_handles->find(expr.left->name);
                        if (shadow != moves->owned_failure_handles->end())
                            builder.CreateStore(llvm::ConstantInt::get(i64, 0), shadow->second);
                    }
                    return value;
                }
            }
            return lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
        }
        case Expression::Kind::Add: {
            llvm::Value* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            if (expr.resolved_type == ScalarType::String) {
                auto runtime = builder.GetInsertBlock()->getModule()->getOrInsertFunction("ores_string_concat",
                    llvm::FunctionType::get(i64, {i64, i64}, false));
                return builder.CreateCall(runtime, {left, right}, "string.concat");
            }
            return checked_signed_arithmetic(builder, llvm::Intrinsic::sadd_with_overflow,
                left, right, "add", moves ? moves->checked_failure : nullptr);
        }
        case Expression::Kind::Subtract: {
            llvm::Value* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            return checked_signed_arithmetic(builder, llvm::Intrinsic::ssub_with_overflow,
                left, right, "sub", moves ? moves->checked_failure : nullptr);
        }
        case Expression::Kind::Multiply: {
            llvm::Value* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            return checked_signed_arithmetic(builder, llvm::Intrinsic::smul_with_overflow,
                left, right, "mul", moves ? moves->checked_failure : nullptr);
        }
        case Expression::Kind::DivideQuantity: {
            auto* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            auto* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            auto* module = builder.GetInsertBlock()->getModule();
            auto* parent = builder.GetInsertBlock()->getParent();
            auto* zero = llvm::BasicBlock::Create(builder.getContext(), "quantity.div.zero", parent);
            auto* range = llvm::BasicBlock::Create(builder.getContext(), "quantity.div.range", parent);
            auto* overflow = llvm::BasicBlock::Create(builder.getContext(), "quantity.div.overflow", parent);
            auto* valid = llvm::BasicBlock::Create(builder.getContext(), "quantity.div.valid", parent);
            builder.CreateCondBr(builder.CreateICmpEQ(right, llvm::ConstantInt::get(i64, 0)), zero, range);
            builder.SetInsertPoint(zero);
            pending_cleanup_v1::fail_operation(builder);
            builder.SetInsertPoint(range);
            auto* minimum = llvm::ConstantInt::get(i64, UINT64_C(1) << 63);
            auto* minus_one = llvm::ConstantInt::getSigned(i64, -1);
            auto* outside = builder.CreateAnd(builder.CreateICmpEQ(left, minimum), builder.CreateICmpEQ(right, minus_one));
            builder.CreateCondBr(outside, overflow, valid);
            builder.SetInsertPoint(overflow);
            pending_cleanup_v1::fail_operation(builder);
            builder.SetInsertPoint(valid);
            return builder.CreateSDiv(left, right, "quantity.div");
        }
        case Expression::Kind::ShiftLeft:
        case Expression::Kind::ShiftRight:
        case Expression::Kind::ShiftUnsignedRight: {
            if (!expr.left || !expr.right)
                throw std::runtime_error("native shift AST missing operand");
            llvm::Value* left = lower(*expr.left, builder, i64, storage,
                                      field_storage, functions, moves);
            llvm::Value* distance = lower(*expr.right, builder, i64, storage,
                                          field_storage, functions, moves);
            // Java/Graal accepts shift distances only in 0..63. LLVM shifts
            // with a distance >= bit width are poison, and masking to 63 would
            // silently admit 64, -1, etc. One unsigned compare rejects negative
            // and oversized distances BEFORE any shift instruction exists.
            auto* module = builder.GetInsertBlock()->getModule();
            auto* parent = builder.GetInsertBlock()->getParent();
            auto* failure = moves ? moves->checked_failure : nullptr;
            auto* invalid = failure ? failure : llvm::BasicBlock::Create(
                builder.getContext(), "shift.distance.invalid", parent);
            auto* valid = llvm::BasicBlock::Create(
                builder.getContext(), "shift.distance.valid", parent);
            builder.CreateCondBr(builder.CreateICmpULT(
                distance, llvm::ConstantInt::get(i64, 64)), valid, invalid);
            if (!failure) {
                builder.SetInsertPoint(invalid);
                pending_cleanup_v1::fail_operation(builder);
            }
            builder.SetInsertPoint(valid);
            if (expr.kind == Expression::Kind::ShiftLeft)
                return builder.CreateShl(left, distance, "shift.left");
            if (expr.kind == Expression::Kind::ShiftRight)
                return builder.CreateAShr(left, distance, "shift.signed.right");
            return builder.CreateLShr(left, distance, "shift.unsigned.right");
        }
        case Expression::Kind::Divide: {
            if (!expr.left || !expr.right)
                throw std::runtime_error("native integer division requires two operands");
            // Keep recoverable and resumable failure semantics out of this
            // terminal-only slice rather than accidentally bypassing cleanup.
            const bool recover = moves && moves->checked_failure && moves->checked_division;
            if (moves && moves->checked_failure && !recover)
                throw std::runtime_error("E_DIVISION_PROFILE_UNSUPPORTED: dynamic division in checked continuation");
            auto* lhs = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            auto* rhs = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            auto* parent = builder.GetInsertBlock()->getParent();
            auto* failed = recover ? moves->checked_failure
                : llvm::BasicBlock::Create(builder.getContext(), "div.trap", parent);
            auto* proceed = llvm::BasicBlock::Create(builder.getContext(), "div.ok", parent);
            auto* zero = builder.CreateICmpEQ(rhs, llvm::ConstantInt::get(i64, 0));
            auto* overflow = builder.CreateAnd(
                builder.CreateICmpEQ(lhs, llvm::ConstantInt::getSigned(i64, INT64_MIN)),
                builder.CreateICmpEQ(rhs, llvm::ConstantInt::getSigned(i64, -1)));
            auto* fault = builder.CreateOr(zero, overflow, "div.fault");
            builder.CreateCondBr(fault, failed, proceed);
            if (!recover) {
                builder.SetInsertPoint(failed);
                pending_cleanup_v1::fail_operation(builder);
            }
            builder.SetInsertPoint(proceed);
            // Defined even in a constant-folded unreachable success block.
            auto* safe = builder.CreateSelect(fault, llvm::ConstantInt::get(i64, 1), rhs);
            return builder.CreateSDiv(lhs, safe, "div");
        }
        case Expression::Kind::Remainder:
        case Expression::Kind::Modulo: {
            if (!expr.left || !expr.right)
                throw std::runtime_error("native Integer.rem/mod requires two operands");
            const bool modulo = expr.kind == Expression::Kind::Modulo;
            llvm::Value* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            // A zero divisor traps, like checked overflow.
            auto* module = builder.GetInsertBlock()->getModule();
            auto* parent = builder.GetInsertBlock()->getParent();
            const bool recover = moves && moves->checked_failure && moves->checked_division;
            auto* failed = recover ? moves->checked_failure
                : llvm::BasicBlock::Create(builder.getContext(), "rem.zero.trap", parent);
            auto* proceed = llvm::BasicBlock::Create(builder.getContext(), "rem.ok", parent);
            builder.CreateCondBr(builder.CreateICmpEQ(right, llvm::ConstantInt::get(i64, 0), "rem.zero"),
                failed, proceed);
            if (!recover) {
                builder.SetInsertPoint(failed);
                pending_cleanup_v1::fail_operation(builder);
            }
            builder.SetInsertPoint(proceed);
            // Any value modulo -1 is 0, including INT64_MIN, but LLVM srem INT64_MIN, -1
            // is poison. srem by 1 is also 0, so divide by 1 in that case instead.
            llvm::Value* minus_one = builder.CreateICmpEQ(right,
                llvm::ConstantInt::getSigned(i64, -1), "rem.minus.one");
            llvm::Value* safe = builder.CreateSelect(minus_one, llvm::ConstantInt::get(i64, 1), right, "rem.divisor");
            llvm::Value* remainder = builder.CreateSRem(left, safe, "srem");
            if (!modulo) return remainder;
            // Euclidean modulus: shift a negative remainder by |divisor|. The true result
            // lies in [0, |divisor|), so wrapping add/sub is exact even for INT64_MIN.
            llvm::Value* negative = builder.CreateICmpSLT(remainder, llvm::ConstantInt::get(i64, 0), "mod.negative");
            llvm::Value* positive_divisor = builder.CreateICmpSGT(right, llvm::ConstantInt::get(i64, 0), "mod.divisor.positive");
            llvm::Value* adjusted = builder.CreateSelect(positive_divisor,
                builder.CreateAdd(remainder, right, "mod.add"),
                builder.CreateSub(remainder, right, "mod.sub"), "mod.adjusted");
            return builder.CreateSelect(negative, adjusted, remainder, "mod");
        }
        case Expression::Kind::BitAnd: {
            llvm::Value* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            return builder.CreateAnd(left, right, "bitand");
        }
        case Expression::Kind::BitOr: {
            llvm::Value* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            return builder.CreateOr(left, right, "bitor");
        }
        case Expression::Kind::BitXor: {
            llvm::Value* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            if (expr.resolved_type == ScalarType::Bool)
                return boolean_xor(builder, left, right, i64);
            return builder.CreateXor(left, right, "bitxor");
        }
        case Expression::Kind::LogicalNot: {
            llvm::Value* value = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            return builder.CreateZExt(
                builder.CreateICmpEQ(value, llvm::ConstantInt::get(i64, 0), "bool.not.i1"),
                i64, "bool.not");
        }
        case Expression::Kind::Equal:
        case Expression::Kind::NotEqual:
        case Expression::Kind::Less:
        case Expression::Kind::LessEqual:
        case Expression::Kind::Greater:
        case Expression::Kind::GreaterEqual: {
            llvm::Value* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            if (expr.left->resolved_type == ScalarType::String) {
                if (expr.kind != Expression::Kind::Equal && expr.kind != Expression::Kind::NotEqual)
                    throw std::runtime_error("native String ordered comparison is not supported");
                auto runtime = builder.GetInsertBlock()->getModule()->getOrInsertFunction("ores_string_equal",
                    llvm::FunctionType::get(i64, {i64, i64}, false));
                llvm::Value* equal = builder.CreateCall(runtime, {left, right}, "string.equal");
                return expr.kind == Expression::Kind::Equal ? equal
                    : builder.CreateZExt(builder.CreateICmpEQ(equal, llvm::ConstantInt::get(i64, 0)), i64, "string.not.equal");
            }
            llvm::Value* compared = nullptr;
            switch (expr.kind) {
                case Expression::Kind::Equal:
                    compared = builder.CreateICmpEQ(left, right, "cmp.eq.i1"); break;
                case Expression::Kind::NotEqual:
                    compared = builder.CreateICmpNE(left, right, "cmp.ne.i1"); break;
                case Expression::Kind::Less:
                    compared = builder.CreateICmpSLT(left, right, "cmp.lt.i1"); break;
                case Expression::Kind::LessEqual:
                    compared = builder.CreateICmpSLE(left, right, "cmp.le.i1"); break;
                case Expression::Kind::Greater:
                    compared = builder.CreateICmpSGT(left, right, "cmp.gt.i1"); break;
                case Expression::Kind::GreaterEqual:
                    compared = builder.CreateICmpSGE(left, right, "cmp.ge.i1"); break;
                default: break;
            }
            return builder.CreateZExt(compared, i64, "cmp.bool");
        }
        case Expression::Kind::LogicalXor: {
            llvm::Value* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            return boolean_xor(builder, left, right, i64);
        }
        case Expression::Kind::LogicalAnd:
        case Expression::Kind::LogicalOr: {
            llvm::Function* parent = builder.GetInsertBlock()->getParent();
            llvm::Value* left = lower(*expr.left, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* leftBool = builder.CreateICmpNE(
                left, llvm::ConstantInt::get(i64, 0), "logic.left.i1");
            llvm::BasicBlock* leftExit = builder.GetInsertBlock();
            llvm::BasicBlock* rhs = llvm::BasicBlock::Create(
                builder.getContext(), "logic.rhs", parent);
            llvm::BasicBlock* merge = llvm::BasicBlock::Create(
                builder.getContext(), "logic.merge", parent);
            if (expr.kind == Expression::Kind::LogicalAnd)
                builder.CreateCondBr(leftBool, rhs, merge);
            else
                builder.CreateCondBr(leftBool, merge, rhs);

            builder.SetInsertPoint(rhs);
            llvm::Value* right = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            llvm::Value* rightBool = builder.CreateICmpNE(
                right, llvm::ConstantInt::get(i64, 0), "logic.right.i1");
            llvm::Value* rightCanonical = builder.CreateZExt(rightBool, i64, "logic.right.bool");
            llvm::BasicBlock* rhsExit = builder.GetInsertBlock();
            builder.CreateBr(merge);

            builder.SetInsertPoint(merge);
            auto* result = builder.CreatePHI(i64, 2, "logic.value");
            result->addIncoming(
                llvm::ConstantInt::get(i64,
                    expr.kind == Expression::Kind::LogicalOr ? 1 : 0),
                leftExit);
            result->addIncoming(rightCanonical, rhsExit);
            return result;
        }
        case Expression::Kind::OverflowCatch: {
            auto& context = builder.getContext();
            auto* parent = builder.GetInsertBlock()->getParent();
            auto* caught = llvm::BasicBlock::Create(context, "overflow.caught", parent);
            auto* joined = llvm::BasicBlock::Create(context, "overflow.joined", parent);
            std::size_t calls = 0;
            auto* value = lower_overflow_catch_value(*expr.left, builder, i64, caught,
                moves ? moves->catch_callees : nullptr,
                [&](const Expression& read) {
                    return lower(read, builder, i64, storage, field_storage, functions, moves);
                }, calls);
            auto* returned = builder.GetInsertBlock();
            builder.CreateBr(joined);
            builder.SetInsertPoint(caught);
            auto* recovered = lower(*expr.right, builder, i64, storage, field_storage, functions, moves);
            auto* handled = builder.GetInsertBlock();
            builder.CreateBr(joined);
            builder.SetInsertPoint(joined);
            auto* result = builder.CreatePHI(i64, 2, "overflow.result");
            result->addIncoming(value, returned);
            result->addIncoming(recovered, handled);
            return result;
        }
        case Expression::Kind::ClosedRecur: {
            if (!valid_closed_recur(expr))
                throw std::runtime_error("E_VALUE_LOOP_PROFILE: invalid closed recur lowering");
            using K = Expression::Kind;
            std::unordered_map<std::string, llvm::Value*> state;
            auto operand = [&](auto&& self, const Expression& e) -> llvm::Value* {
                if (e.kind == K::Integer) return llvm::ConstantInt::getSigned(i64, e.integer);
                if (e.kind == K::Boolean) return llvm::ConstantInt::get(i64, e.boolean ? 1 : 0);
                if (e.kind == K::Variable) return state.at(e.name);
                auto* lhs = self(self, *e.left);
                if (e.kind == K::Negate)
                    return checked_signed_arithmetic(builder, llvm::Intrinsic::ssub_with_overflow,
                        llvm::ConstantInt::get(i64, 0), lhs, "recur.neg");
                auto* rhs = self(self, *e.right);
                llvm::Value* cmp = nullptr;
                switch (e.kind) {
                    case K::Add: return checked_signed_arithmetic(builder, llvm::Intrinsic::sadd_with_overflow, lhs, rhs, "recur.add");
                    case K::Subtract: return checked_signed_arithmetic(builder, llvm::Intrinsic::ssub_with_overflow, lhs, rhs, "recur.sub");
                    case K::Multiply: return checked_signed_arithmetic(builder, llvm::Intrinsic::smul_with_overflow, lhs, rhs, "recur.mul");
                    case K::Equal: cmp = builder.CreateICmpEQ(lhs, rhs); break;
                    case K::NotEqual: cmp = builder.CreateICmpNE(lhs, rhs); break;
                    case K::Less: cmp = builder.CreateICmpSLT(lhs, rhs); break;
                    case K::LessEqual: cmp = builder.CreateICmpSLE(lhs, rhs); break;
                    case K::Greater: cmp = builder.CreateICmpSGT(lhs, rhs); break;
                    case K::GreaterEqual: cmp = builder.CreateICmpSGE(lhs, rhs); break;
                    default: throw std::runtime_error("invalid closed recur operand");
                }
                return builder.CreateZExt(cmp, i64);
            };
            std::vector<llvm::Value*> initial;
            for (std::size_t i = 0; i < expr.recur_names.size(); ++i) {
                auto* v = operand(operand, *expr.recur_initializers[i]);
                initial.push_back(v);
                state.emplace(expr.recur_names[i], v);
            }
            auto* entry = builder.GetInsertBlock();
            auto* fn = entry->getParent();
            auto* header = llvm::BasicBlock::Create(builder.getContext(), "recur.header", fn);
            auto* join = llvm::BasicBlock::Create(builder.getContext(), "recur.join", fn);
            builder.CreateBr(header);
            builder.SetInsertPoint(header);
            std::vector<llvm::PHINode*> phis;
            for (std::size_t i = 0; i < initial.size(); ++i) {
                auto* phi = builder.CreatePHI(i64, 2, "recur.state");
                phi->addIncoming(initial[i], entry);
                phis.push_back(phi);
                state.at(expr.recur_names[i]) = phi;
            }
            std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> exits;
            for (std::size_t i = 0; i < expr.recur_predicates.size(); ++i) {
                auto* condition = operand(operand, *expr.recur_predicates[i]);
                auto* taken = llvm::BasicBlock::Create(builder.getContext(), "recur.break", fn);
                auto* next = llvm::BasicBlock::Create(builder.getContext(), "recur.next", fn);
                builder.CreateCondBr(builder.CreateICmpNE(condition, llvm::ConstantInt::get(i64, 0)), taken, next);
                builder.SetInsertPoint(taken);
                auto* value = operand(operand, *expr.recur_results[i]);
                exits.emplace_back(value, builder.GetInsertBlock());
                builder.CreateBr(join);
                builder.SetInsertPoint(next);
            }
            std::vector<llvm::Value*> updates;
            for (const auto& update : expr.recur_updates) updates.push_back(operand(operand, *update));
            auto* backedge = builder.GetInsertBlock();
            for (std::size_t i = 0; i < phis.size(); ++i) phis[i]->addIncoming(updates[i], backedge);
            builder.CreateBr(header);
            builder.SetInsertPoint(join);
            auto* result = builder.CreatePHI(i64, static_cast<unsigned>(exits.size()), "recur.result");
            for (const auto& exit : exits) result->addIncoming(exit.first, exit.second);
            return result;
        }
        case Expression::Kind::Conditional: {
            // Type admission has proven a bool condition and compatible arm
            // result types; ownership admission has proven a valid affine join.
            // Evaluate the condition once, then only the selected value arm.
            llvm::Value* conditionValue = nullptr;
            if (expr.condition) {
                conditionValue = lower(*expr.condition, builder, i64,
                    storage, field_storage, functions, moves);
            } else {
                llvm::Value* lhs = lower(*expr.condition_lhs, builder, i64,
                    storage, field_storage, functions, moves);
                llvm::Value* rhs = lower(*expr.condition_rhs, builder, i64,
                    storage, field_storage, functions, moves);
                conditionValue = builder.CreateZExt(
                    builder.CreateICmpEQ(lhs, rhs, "ternary.eq.i1"),
                    i64, "ternary.eq");
            }
            llvm::Value* condition = builder.CreateICmpNE(
                conditionValue, llvm::ConstantInt::get(i64, 0), "ternary.cond.i1");
            llvm::Function* parent = builder.GetInsertBlock()->getParent();
            llvm::BasicBlock* whenTrue = llvm::BasicBlock::Create(
                builder.getContext(), "ternary.true", parent);
            llvm::BasicBlock* whenFalse = llvm::BasicBlock::Create(
                builder.getContext(), "ternary.false", parent);
            llvm::BasicBlock* merge = llvm::BasicBlock::Create(
                builder.getContext(), "ternary.merge", parent);
            builder.CreateCondBr(condition, whenTrue, whenFalse);

            builder.SetInsertPoint(whenTrue);
            llvm::Value* trueValue = lower(*expr.when_true, builder, i64,
                storage, field_storage, functions, moves);
            llvm::BasicBlock* trueExit = builder.GetInsertBlock();
            builder.CreateBr(merge);

            builder.SetInsertPoint(whenFalse);
            llvm::Value* falseValue = lower(*expr.when_false, builder, i64,
                storage, field_storage, functions, moves);
            llvm::BasicBlock* falseExit = builder.GetInsertBlock();
            builder.CreateBr(merge);

            builder.SetInsertPoint(merge);
            auto* value = builder.CreatePHI(i64, 2, "ternary.value");
            value->addIncoming(trueValue, trueExit);
            value->addIncoming(falseValue, falseExit);
            return value;
        }
        case Expression::Kind::Call: {
            const std::string call_selector = native_function_slot(
                expr.name, expr.arguments.size());
            llvm::Function* callee = require_native_entry(functions, call_selector, "call declaration");
            if (moves && moves->frozen_scalar_dispatch) {
                const auto* witness = moves->frozen_scalar_dispatch->find_direct(call_selector);
                if (witness) {
                    if (!moves->frozen_scalar_callees || !moves->frozen_scalar_symbols)
                        throw std::runtime_error("native AOT static call lacks frozen target ledger");
                    const auto frozen_callee = moves->frozen_scalar_callees->find(call_selector);
                    const auto frozen_symbol = moves->frozen_scalar_symbols->find(call_selector);
                    if (frozen_callee == moves->frozen_scalar_callees->end() ||
                        frozen_symbol == moves->frozen_scalar_symbols->end() ||
                        frozen_callee->second != callee)
                        throw std::runtime_error("native AOT static call callee identity mismatch");
                    std::vector<std::string> formal_labels;
                    formal_labels.reserve(witness->parameter_abi.size());
                    if (callee->arg_size() < witness->parameter_abi.size())
                        throw std::runtime_error("native AOT static call formal ABI mismatch");
                    for (std::size_t i = 0; i < witness->parameter_abi.size(); ++i)
                        formal_labels.push_back(callee->getArg(i)->getName().str());
                    verify_native_i64_scalar_call_witness(
                        *witness, call_selector, frozen_symbol->second,
                        callee->getName().str(), expr.arguments.size(), formal_labels,
                        callee->getLinkage() == llvm::GlobalValue::InternalLinkage);
                }
            }
            const std::vector<std::size_t> no_hidden;
            const auto& hidden = moves && moves->class_array_parameters
                ? require_native_entry(*moves->class_array_parameters, call_selector, "call region parameters") : no_hidden;
            const bool owning = moves && moves->owning_results &&
                require_native_entry(*moves->owning_results, call_selector, "call owning-result metadata");
            if (callee->arg_size() != expr.arguments.size() + hidden.size() + (owning ? 2 : 0)) {
                throw std::runtime_error("native named call argument count mismatch");
            }
            if (!expr.argument_names.empty()
                    && expr.argument_names.size() != expr.arguments.size()) {
                throw std::runtime_error("invalid native call label layout");
            }
            std::vector<llvm::Value*> ordered(expr.arguments.size(), nullptr);
            std::vector<const Expression*> ordered_source(expr.arguments.size(), nullptr);
            std::vector<bool> filled(expr.arguments.size(), false);
            struct ElementWriteback {
                llvm::Value* token;
                llvm::Value* slot;
                llvm::StructType* shape;
                const ClassDecl* cls;
            };
            std::vector<ElementWriteback> element_writebacks;
            std::vector<llvm::Value*> temporary_arrays;
            std::vector<RegionMoveLowering::TemporaryClassLoan> temporary_classes;
            std::size_t positional = 0;
            bool named_seen = false;
            for (std::size_t i = 0; i < expr.arguments.size(); ++i) {
                const std::string label = expr.argument_names.empty()
                        ? std::string{} : expr.argument_names[i];
                std::size_t target;
                if (!label.empty()) {
                    named_seen = true;
                    target = 0;
                    bool matched = false;
                    for (const auto& formal : callee->args()) {
                        if (formal.getName().str() == label) {
                            matched = true;
                            break;
                        }
                        ++target;
                    }
                    if (!matched) {
                        throw std::runtime_error("unknown native named argument '" + label + "'");
                    }
                } else {
                    if (named_seen) {
                        throw std::runtime_error("native positional argument after named argument");
                    }
                    target = positional++;
                }
                if (target >= ordered.size() || filled[target]) {
                    throw std::runtime_error("duplicate native named call binding");
                }
                filled[target] = true;
                ordered_source[target] = expr.arguments[i].get();
                // Emit instructions in source order, not in formal-slot order.
                const auto& argument = *expr.arguments[i];
                if (argument.kind == Expression::Kind::ArrayConstruct && argument.native_array_loan) {
                    if (!moves || !moves->borrow_array_literal)
                        throw std::runtime_error("Array.of call lacks checked temporary owner lowering");
                    auto* slot = moves->borrow_array_literal(argument);
                    temporary_arrays.push_back(slot);
                    ordered[target] = slot;
                } else if (argument.temporary_class_loan) {
                    if (!moves || !moves->borrow_temporary_class || !argument.left ||
                            argument.kind != Expression::Kind::Borrow)
                        throw std::runtime_error("temporary class loan lacks checked fresh owner");
                    auto temporary = moves->borrow_temporary_class(*argument.left);
                    ordered[target] = builder.CreatePointerCast(temporary.slot, callee->getFunctionType()->getParamType(target));
                    temporary_classes.push_back(std::move(temporary));
                } else if (argument.consumed_class_argument) {
                    if (!moves || argument.resolved_class.empty() ||
                            moves->layouts->at(argument.resolved_class).owns_arrays ||
                            !moves->layouts->at(argument.resolved_class).subobjects.empty())
                        throw std::runtime_error("consuming nominal call requires a class without arrays or nested classes");
                    if (argument.kind == Expression::Kind::Take && argument.left &&
                            argument.left->kind == Expression::Kind::Variable) {
                        ordered[target] = builder.CreatePointerCast(storage.at(argument.left->name),
                            callee->getFunctionType()->getParamType(target));
                    } else if (argument.kind == Expression::Kind::Call ||
                            (argument.kind == Expression::Kind::RecordConstruct &&
                             moves->layouts->requires_owned_result(argument.resolved_class))) {
                        ordered[target] = builder.CreatePointerCast(moves->borrow_temporary_class(argument).slot,
                            callee->getFunctionType()->getParamType(target));
                    } else if (argument.kind == Expression::Kind::RecordConstruct) {
                        const auto& cls = *moves->record_classes->at(argument.resolved_class);
                        auto* token = lower(argument, builder, i64, storage, field_storage, functions, moves);
                        auto* schema = llvm::ConstantInt::get(i64, moves->record_schemas->at(cls.name));
                        builder.CreateCall(moves->record_check, {token, schema});
                        auto* shape = llvm::StructType::get(builder.getContext(), std::vector<llvm::Type*>(cls.fields.size(), i64));
                        auto* slot = entry_alloca(builder, shape, nullptr, "consumed.class.storage");
                        for (std::size_t k = 0; k < cls.fields.size(); ++k) {
                            auto* value = builder.CreateCall(moves->record_get,
                                {token, schema, llvm::ConstantInt::get(i64, k)}, "consumed.class.field");
                            builder.CreateStore(value, builder.CreateStructGEP(shape, slot, static_cast<unsigned>(k)));
                        }
                        ordered[target] = builder.CreatePointerCast(slot, callee->getFunctionType()->getParamType(target));
                    } else {
                        throw std::runtime_error("unsupported consumed nominal call source");
                    }
                } else if (argument.left && argument.left->array_element_loan &&
                        (argument.kind == Expression::Kind::Borrow || argument.kind == Expression::Kind::BorrowMut)) {
                    const auto& element = *argument.left;
                    if (!moves || !element.indexed_projection || element.resolved_class.empty())
                        throw std::runtime_error("native array element borrow lacks checked nominal authority");
                    const auto& cls = *moves->record_classes->at(element.resolved_class);
                    auto* token = lower(element, builder, i64, storage, field_storage, functions, moves);
                    auto* schema = llvm::ConstantInt::get(i64, moves->record_schemas->at(cls.name));
                    builder.CreateCall(moves->record_check, {token, schema});
                    auto* shape = llvm::StructType::get(builder.getContext(), std::vector<llvm::Type*>(cls.fields.size(), i64));
                    auto* slot = entry_alloca(builder, shape, nullptr, "array.element.loan.storage");
                    for (std::size_t k = 0; k < cls.fields.size(); ++k) {
                        auto* field = builder.CreateCall(moves->record_get,
                            {token, schema, llvm::ConstantInt::get(i64, k)}, "array.element.loan.field");
                        builder.CreateStore(field, builder.CreateStructGEP(shape, slot, static_cast<unsigned>(k)));
                    }
                    if (argument.kind == Expression::Kind::BorrowMut)
                        element_writebacks.push_back({token, slot, shape, &cls});
                    ordered[target] = builder.CreatePointerCast(slot, callee->getFunctionType()->getParamType(target));
                } else {
                    ordered[target] = lower(argument, builder, i64, storage, field_storage, functions, moves);
                }
            }
            for (std::size_t parameter : hidden) {
                const auto& arg = *ordered_source.at(parameter);
                if (arg.kind == Expression::Kind::ArrayConstruct && arg.native_array_loan) {
                    ordered.push_back(moves->array_region);
                    continue;
                }
                if (!arg.left || (arg.kind != Expression::Kind::Borrow && arg.kind != Expression::Kind::BorrowMut))
                    throw std::runtime_error("collection class argument lacks checked borrowed provenance");
                if (arg.native_array_loan) {
                    ordered.push_back(receiver_array_region(*arg.left, moves));
                } else if (arg.temporary_class_loan) {
                    ordered.push_back(moves->array_region);
                } else if (arg.left->array_element_loan) {
                    ordered.push_back(receiver_array_region(*arg.left->left, moves));
                } else {
                    if (arg.left->kind != Expression::Kind::Variable && arg.left->kind != Expression::Kind::Field)
                        throw std::runtime_error("collection class argument lacks named borrowed provenance");
                    ordered.push_back(moves->class_array_regions->at(native_place_key(*arg.left)));
                }
            }
            if (owning) {
                if (!moves->result_destination)
                    throw std::runtime_error("owning call result requires explicit destination ownership");
                ordered.push_back(moves->result_destination);
                // Null for a class without arrays: nothing is transferred.
                ordered.push_back(moves->result_region ? moves->result_region
                    : llvm::ConstantPointerNull::get(builder.getPtrTy()));
            }
            auto* call = builder.CreateCall(callee, ordered,
                callee->getReturnType()->isVoidTy() ? "" : "call");
            const auto refresh_lent_arrays = [&] {
                if (!moves || !moves->lent_array_shadows) return;
                std::vector<std::string> keys;
                for (const auto* argument : ordered_source) {
                    if (argument->kind != Expression::Kind::BorrowMut) continue;
                    const auto place = native_place_key(*argument->left) + ".";
                    for (const auto& [key, shadow] : *moves->lent_array_shadows)
                        if (key.rfind(place, 0) == 0 && field_storage.count(key)) keys.push_back(key);
                }
                std::sort(keys.begin(), keys.end());
                for (const auto& key : keys)
                    builder.CreateStore(builder.CreateLoad(i64, field_storage.at(key)), moves->lent_array_shadows->at(key));
            };
            for (auto temporary = temporary_classes.rbegin(); temporary != temporary_classes.rend(); ++temporary)
                for (auto shadow = temporary->array_shadows.rbegin(); shadow != temporary->array_shadows.rend(); ++shadow) {
                    auto* handle = builder.CreateLoad(i64, *shadow);
                    builder.CreateCall(moves->array_drop, {moves->array_region, handle});
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0), *shadow);
                }
            for (auto temporary = temporary_arrays.rbegin(); temporary != temporary_arrays.rend(); ++temporary) {
                auto* handle = builder.CreateLoad(i64, *temporary);
                builder.CreateCall(moves->array_drop, {moves->array_region, handle});
                builder.CreateStore(llvm::ConstantInt::get(i64, 0), *temporary);
            }
            // Exclusive call loans freeze the original array root until the
            // physical call returns. Publish scalar mutations to its same
            // checked record identity before releasing the source loan.
            if (!element_writebacks.empty()) {
                auto* module = builder.GetInsertBlock()->getModule();
                auto write_field = module->getOrInsertFunction("ores_record_set",
                    llvm::FunctionType::get(i64, {i64, i64, i64, i64}, false));
                for (const auto& loan : element_writebacks) {
                    auto* schema = llvm::ConstantInt::get(i64, moves->record_schemas->at(loan.cls->name));
                    for (std::size_t k = 0; k < loan.cls->fields.size(); ++k) {
                        const auto& field = loan.cls->fields[k];
                        if (field.final_field || field.int_array) continue;
                        auto* value = builder.CreateLoad(i64,
                            builder.CreateStructGEP(loan.shape, loan.slot, static_cast<unsigned>(k)));
                        builder.CreateCall(write_field, {loan.token, schema, llvm::ConstantInt::get(i64, k), value});
                    }
                }
            }
            if (owning && moves->status_results &&
                    moves->status_results->count(native_function_slot(expr.name, expr.arguments.size()))) {
                if (!moves->resource_failure || !moves->array_failure_status)
                    throw std::runtime_error("ordered factory call lacks caller failure cleanup");
                auto* function = builder.GetInsertBlock()->getParent();
                auto& context = function->getContext();
                auto* ok = llvm::BasicBlock::Create(context, "owning.call.ok", function);
                auto* denied = llvm::BasicBlock::Create(context, "owning.call.denied", function);
                builder.CreateCondBr(builder.CreateICmpEQ(call, llvm::ConstantInt::get(i64, 0)), ok, denied);
                builder.SetInsertPoint(denied);
                auto* valid = builder.CreateOr(
                    builder.CreateICmpEQ(call, llvm::ConstantInt::get(i64, 1)),
                    builder.CreateICmpEQ(call, llvm::ConstantInt::get(i64, 2)));
                auto* status = builder.CreateSelect(valid,
                    builder.CreateTrunc(call, builder.getInt32Ty()),
                    llvm::ConstantInt::get(builder.getInt32Ty(), 0xffffffffULL));
                builder.CreateStore(status, moves->array_failure_status);
                builder.CreateBr(moves->resource_failure);
                builder.SetInsertPoint(ok);
                refresh_lent_arrays();
                return llvm::ConstantInt::get(i64, 0);
            }
            if (moves && moves->guest_frame_exhausted) {
                // Scalar recursive execution only: short-circuit immediately
                // after every guest call, including calls in argument lists.
                // Otherwise an arithmetic overflow on the error sentinel
                // could still turn a budget failure into llvm.trap/abort.
                llvm::Value* exhausted = builder.CreateLoad(
                    builder.getInt1Ty(), moves->guest_frame_exhausted,
                    "atto.call.exhausted");
                auto* parent = builder.GetInsertBlock()->getParent();
                auto* continue_block = llvm::BasicBlock::Create(
                    builder.getContext(), "atto.call.continue", parent);
                builder.CreateCondBr(
                    exhausted, moves->guest_frame_failed_return, continue_block);
                builder.SetInsertPoint(continue_block);
            }
            refresh_lent_arrays();
            return call;
        }
    }
    throw std::runtime_error("invalid expression kind while lowering LLVM IR");
}

std::string emit_native_continuation(const NativeContinuationProgram& task) {
    using Operation = NativeContinuationProgram::Operation;
    llvm::LLVMContext context;
    llvm::Module module("oreslang-source-continuation", context);
    llvm::IRBuilder<> b(context);
    auto* i32 = b.getInt32Ty();
    auto* i64 = b.getInt64Ty();
    auto* ptr = b.getPtrTy();
    auto arm = module.getOrInsertFunction("oreslang_source_continuation_arm",
        llvm::FunctionType::get(i32, {ptr, i32, i32, i32, i64}, false));
    auto run = module.getOrInsertFunction("oreslang_source_continuation_run",
        llvm::FunctionType::get(i32, {i32, ptr, i32, i32, ptr}, false));
    static_assert(ORES_SOURCE_CONT_QUANTUM_DEFAULT ==
        runtime::SourceCooperationQuantum::kMaxBackedgesPerDispatch);
    static_assert(ORES_SOURCE_CONT_QUANTUM_MIN ==
        runtime::SourceCooperationQuantum::kMinConfiguredBackedges);
    static_assert(ORES_SOURCE_CONT_QUANTUM_MAX ==
        runtime::SourceCooperationQuantum::kMaxConfiguredBackedges);
    auto quantum = module.getOrInsertFunction("oreslang_source_continuation_quantum",
        llvm::FunctionType::get(i32, {ptr}, false));
    llvm::FunctionCallee join;
    if (task.child.result && !task.async_iterator)
        join = module.getOrInsertFunction("oreslang_source_continuation_join",
            llvm::FunctionType::get(i32, {ptr, i32, i32, ptr}, false));
    llvm::FunctionCallee channel;
    if (task.data_channel)
        channel = module.getOrInsertFunction("oreslang_source_continuation_channel",
            llvm::FunctionType::get(i32, {ptr, i32, i32, i32, i64, ptr}, false));
    llvm::FunctionCallee leave_critical;
    if (task.critical_gate)
        leave_critical = module.getOrInsertFunction("oreslang_source_continuation_leave_critical",
            llvm::FunctionType::get(i32, {ptr, i32}, false));
    llvm::FunctionCallee begin_channel_future, await_channel_future;
    if (task.channel_futures) {
        begin_channel_future = module.getOrInsertFunction("oreslang_source_continuation_begin_channel_future",
            llvm::FunctionType::get(i32, {ptr, i32, i32, i32, i64}, false));
        await_channel_future = module.getOrInsertFunction("oreslang_source_continuation_await_channel_future",
            llvm::FunctionType::get(i32, {ptr, i32, i32, i32, ptr}, false));
    }
    auto* step = llvm::Function::Create(
        llvm::FunctionType::get(i32, {ptr, i32, i32, ptr, i64, ptr}, false),
        llvm::Function::InternalLinkage, "__oreslang_source_continuation_step", module);
    auto* scope = step->getArg(0);
    auto* lane = step->getArg(1);
    auto* pc = step->getArg(2);
    auto* frame = step->getArg(3);
    auto* input = step->getArg(4);
    auto* result = step->getArg(5);
    auto* entry = llvm::BasicBlock::Create(context, "entry", step);
    auto* root = llvm::BasicBlock::Create(context, "root", step);
    auto* child = task.child.result ? llvm::BasicBlock::Create(context, "child", step) : nullptr;
    auto* invalid = llvm::BasicBlock::Create(context, "invalid", step);
    b.SetInsertPoint(entry);
    auto* dispatch = b.CreateSwitch(lane, invalid, 2);
    dispatch->addCase(b.getInt32(ORES_SOURCE_CONT_ROOT), root);
    if (child) dispatch->addCase(b.getInt32(ORES_SOURCE_CONT_CHILD), child);
    b.SetInsertPoint(invalid);
    b.CreateRet(b.getInt32(ORES_SOURCE_CONT_FAILED));

    std::uint32_t services = (task.data_channel || task.async_iterator)
        ? ORES_SOURCE_CONT_CHANNELS : 0;
    if (task.async_iterator) services |= ORES_SOURCE_CONT_ITERATOR;
    else if (child) services |= ORES_SOURCE_CONT_SCALAR_JOIN;
    if (task.critical_gate) services |= ORES_SOURCE_CONT_CRITICAL_GATE;
    if (task.channel_futures) services |= ORES_SOURCE_CONT_CHANNEL_FUTURES;
    std::unordered_map<const llvm::BasicBlock*, const llvm::BasicBlock*> checkpoint_exits;
    auto emit_activation = [&](const NativeContinuationProgram::Activation& activation,
                               llvm::BasicBlock* start) {
        b.SetInsertPoint(start);
        std::unordered_map<std::string, llvm::Value*> locals;
        std::unordered_map<std::string, llvm::Value*> iterator_item_tags;
        const bool has_backedge = std::any_of(activation.steps.begin(), activation.steps.end(),
            [](const auto& operation) { return operation.operation == Operation::Backedge; });
        llvm::Value* reductions = nullptr;
        llvm::Value* dispatch_quantum = nullptr;
        if (has_backedge) {
            services |= ORES_SOURCE_CONT_REDUCTIONS;
            dispatch_quantum = b.CreateCall(quantum, {scope}, "dispatch.quantum");
            reductions = b.CreateAlloca(i32, nullptr, "dispatch.backedges");
            b.CreateStore(b.getInt32(0), reductions);
        }
        auto add_slot = [&](const std::string& binding) {
            if (binding.empty() || locals.count(binding)) return;
            if (locals.size() >= ORES_SOURCE_CONT_FRAME_SLOTS)
                throw std::runtime_error("native continuation exceeds its scalar frame slots");
            locals.emplace(binding, b.CreateInBoundsGEP(
                i64, frame, b.getInt32(locals.size()), binding));
        };
        for (const auto& operation : activation.steps) {
            if (operation.operation == Operation::IteratorNext) {
                const auto value = operation.binding + ".value";
                const auto tag = operation.binding + ".done";
                add_slot(value);
                add_slot(tag);
                iterator_item_tags.emplace(value, locals.at(tag));
            } else {
                add_slot(operation.binding);
            }
        }
        std::vector<llvm::BasicBlock*> code;
        for (std::size_t i = 0; i <= activation.steps.size(); ++i)
            code.push_back(llvm::BasicBlock::Create(context, start->getName() + ".step", step));
        auto* resume = b.CreateSwitch(pc, invalid, activation.steps.size() + 1);
        resume->addCase(b.getInt32(0), code.front());
        RegionMoveLowering arithmetic;
        arithmetic.checked_failure = invalid;
        arithmetic.iterator_item_tags = &iterator_item_tags;
        auto lower_scalar = [&](const Expression& expression) {
            return lower(expression, b, i64, locals, {}, {}, &arithmetic);
        };
        auto immediate_or_resume = [&](llvm::Value* status, llvm::ConstantInt* state,
                llvm::BasicBlock* next, llvm::Value* received) {
            auto* suspend = llvm::BasicBlock::Create(context, "operation.pending", step);
            b.CreateCondBr(b.CreateICmpEQ(status, b.getInt32(ORES_SOURCE_CONT_ENTERED)), next, suspend);
            b.SetInsertPoint(suspend);
            b.CreateRet(status);
            if (!received) {
                resume->addCase(state, next);
                return;
            }
            auto* delivery = llvm::BasicBlock::Create(context, "operation.delivery", step);
            resume->addCase(state, delivery);
            b.SetInsertPoint(delivery);
            b.CreateStore(input, received);
            b.CreateBr(next);
        };
        for (std::size_t i = 0; i < activation.steps.size(); ++i) {
            const auto& operation = activation.steps[i];
            auto* next = code[i + 1];
            b.SetInsertPoint(code[i]);
            std::uint32_t opcode = 0;
            switch (operation.operation) {
                case Operation::Read:
                case Operation::Write: {
                    const auto state = b.getInt32(i + 1);
                    const bool write = operation.operation == Operation::Write;
                    auto* received = write ? nullptr : locals.at(operation.binding);
                    auto* payload = write ? lower_scalar(*operation.value) : b.getInt64(0);
                    auto* status = b.CreateCall(channel, {scope, lane, state,
                        b.getInt32(write ? ORES_SOURCE_CONT_WRITE : ORES_SOURCE_CONT_READ),
                        payload, write ? llvm::ConstantPointerNull::get(ptr) : received});
                    immediate_or_resume(status, state, next, received);
                    continue;
                }
                case Operation::BeginRead:
                case Operation::BeginWrite: {
                    auto* value = operation.value ? lower_scalar(*operation.value) : b.getInt64(0);
                    auto* submitted = b.CreateCall(begin_channel_future,
                        {scope, lane, b.getInt32(operation.target),
                            b.getInt32(operation.operation == Operation::BeginWrite), value});
                    b.CreateCondBr(b.CreateICmpNE(submitted, b.getInt32(0)), next, invalid);
                    continue;
                }
                case Operation::AwaitChannel: {
                    const auto state = b.getInt32(i + 1);
                    const bool read = !operation.binding.empty();
                    auto* output = read ? locals.at(operation.binding) : result;
                    auto* status = b.CreateCall(await_channel_future,
                        {scope, lane, b.getInt32(operation.target), state, output});
                    immediate_or_resume(status, state, next, read ? output : nullptr);
                    continue;
                }
                case Operation::Join: {
                    const auto state = b.getInt32(i + 1);
                    auto* output = locals.at(operation.binding);
                    auto* status = b.CreateCall(join, {scope, lane, state, output});
                    immediate_or_resume(status, state, next, output);
                    continue;
                }
                case Operation::IteratorNext: opcode = ORES_SOURCE_CONT_ITER_NEXT; break;
                case Operation::IteratorClose: opcode = ORES_SOURCE_CONT_ITER_CLOSE; break;
                case Operation::Yield: opcode = ORES_SOURCE_CONT_ITER_YIELD; break;
                case Operation::CriticalEnter: {
                    const auto state = b.getInt32(i + 1);
                    auto* admission = b.CreateCall(arm, {scope, lane, state,
                        b.getInt32(ORES_SOURCE_CONT_CRITICAL), b.getInt64(0)});
                    auto* suspend = llvm::BasicBlock::Create(context, "critical.pending", step);
                    b.CreateCondBr(b.CreateICmpEQ(admission, b.getInt32(ORES_SOURCE_CONT_ENTERED)),
                        next, suspend);
                    b.SetInsertPoint(suspend);
                    b.CreateRet(admission);
                    resume->addCase(state, next);
                    continue;
                }
                case Operation::CriticalLeave:
                case Operation::CriticalReturn: {
                    auto* value = operation.value ? lower_scalar(*operation.value) : nullptr;
                    auto* after_release = value
                        ? llvm::BasicBlock::Create(context, "critical.return", step) : next;
                    auto* released = b.CreateCall(leave_critical, {scope, lane});
                    b.CreateCondBr(b.CreateICmpEQ(released, b.getInt32(1)), after_release, invalid);
                    if (value) {
                        b.SetInsertPoint(after_release);
                        b.CreateStore(value, result);
                        b.CreateRet(b.getInt32(ORES_SOURCE_CONT_DONE));
                    }
                    continue;
                }
                case Operation::Sleep:
                    services |= ORES_SOURCE_CONT_TIMERS;
                    opcode = ORES_SOURCE_CONT_SLEEP;
                    break;
                case Operation::Readable:
                    services |= ORES_SOURCE_CONT_IO;
                    opcode = ORES_SOURCE_CONT_READABLE;
                    break;
                case Operation::Cooperate:
                    services |= ORES_SOURCE_CONT_TASKS;
                    opcode = ORES_SOURCE_CONT_COOPERATE;
                    break;
                case Operation::Store:
                    b.CreateStore(lower_scalar(*operation.value), locals.at(operation.binding));
                    b.CreateBr(next);
                    continue;
                case Operation::Branch:
                    b.CreateCondBr(b.CreateICmpNE(lower_scalar(*operation.value), b.getInt64(0)),
                        next, code.at(operation.target));
                    continue;
                case Operation::Jump:
                    b.CreateBr(code.at(operation.target));
                    continue;
                case Operation::Backedge: {
                    services |= ORES_SOURCE_CONT_TASKS;
                    opcode = ORES_SOURCE_CONT_COOPERATE;
                    next = code.at(operation.target);
                    auto* committed = b.CreateAdd(b.CreateLoad(i32, reductions),
                        b.getInt32(1), "dispatch.backedges.committed");
                    b.CreateStore(committed, reductions);
                    auto* exhausted = llvm::BasicBlock::Create(context, "backedge.cooperate", step);
                    // Only a committed backedge consumes the dispatch budget.
                    // The loop returns to the scheduler at the cap, with all
                    // live scalar state already stored in its activation.
                    const auto* checkpoint = b.GetInsertBlock();
                    b.CreateCondBr(b.CreateICmpULT(committed, dispatch_quantum),
                        next, exhausted);
                    checkpoint_exits.emplace(checkpoint, exhausted);
                    b.SetInsertPoint(exhausted);
                    break;
                }
            }
            llvm::Value* payload = b.getInt64(operation.delay_ns);
            if (operation.value) payload = lower_scalar(*operation.value);
            const auto state = b.getInt32(i + 1);
            b.CreateRet(b.CreateCall(arm, {scope, lane, state, b.getInt32(opcode), payload}));
            // Only scheduler reentry can assign a delivered result. Ordinary
            // control-flow edges directly enter the following operation.
            if (!operation.binding.empty()) {
                auto* delivery = llvm::BasicBlock::Create(context, "resume.delivery", step);
                resume->addCase(state, delivery);
                b.SetInsertPoint(delivery);
                if (operation.operation == Operation::IteratorNext) {
                    b.CreateStore(input, locals.at(operation.binding + ".value"));
                    auto* input_done = b.CreateInBoundsGEP(i64, frame,
                        b.getInt32(ORES_SOURCE_CONT_INPUT_DONE_SLOT), "iterator.input.done");
                    b.CreateStore(b.CreateLoad(i64, input_done), locals.at(operation.binding + ".done"));
                } else {
                    b.CreateStore(input, locals.at(operation.binding));
                }
                b.CreateBr(next);
            } else {
                resume->addCase(state, next);
            }
        }
        b.SetInsertPoint(code.back());
        b.CreateStore(lower_scalar(*activation.result), result);
        b.CreateRet(b.getInt32(ORES_SOURCE_CONT_DONE));
    };
    emit_activation(task.root, root);
    if (child) emit_activation(task.child, child);

    auto* main = llvm::Function::Create(llvm::FunctionType::get(i32, {i32, ptr}, false),
        llvm::Function::ExternalLinkage, "main", module);
    b.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", main));
    b.CreateRet(b.CreateCall(run, {main->getArg(0), main->getArg(1), b.getInt32(task.capacity),
        b.getInt32(services), step}));

    std::string diagnostics;
    llvm::raw_string_ostream errors(diagnostics);
    if (llvm::verifyModule(module, &errors))
        throw std::runtime_error("invalid native continuation IR: " + errors.str());
    // Verify the actual emitted step CFG, including resume and failure
    // branches, before returning IR. Only the committed reduction gates
    // emitted above are eligible cuts; ordinary immediate-ready paths are not.
    std::unordered_map<const llvm::BasicBlock*, std::size_t> block_ids;
    for (const auto& block : *step) block_ids.emplace(&block, block_ids.size());
    std::vector<std::vector<std::size_t>> graph(block_ids.size());
    std::vector<bool> cuts(block_ids.size(), false);
    for (const auto& block : *step) {
        const auto id = block_ids.at(&block);
        for (const auto* successor : llvm::successors(&block))
            graph[id].push_back(block_ids.at(successor));
        const auto gate = checkpoint_exits.find(&block);
        if (gate == checkpoint_exits.end()) continue;
        const auto* branch = llvm::dyn_cast<llvm::BranchInst>(block.getTerminator());
        if (!branch || !branch->isConditional() ||
                branch->getSuccessor(1) != gate->second ||
                !llvm::isa<llvm::ReturnInst>(gate->second->getTerminator()))
            throw std::runtime_error("invalid emitted continuation checkpoint gate");
        cuts[id] = true;
    }
    if (!checkpoint_graph_v1::allCyclesCrossCheckpoint(graph, cuts))
        throw std::runtime_error("native continuation CFG has a cycle without a reduction checkpoint");
    std::string result_ir;
    llvm::raw_string_ostream output(result_ir);
    module.print(output, nullptr);
    return output.str();
}

} // namespace

/** `atto_actor_<Type>_migrations_v1` and one pure function per block, matching
 *  AttoActorMigrationV1 in runtime/AttoActorDeployV1.h. A function returns 1
 *  when checked arithmetic fails, and the runtime then keeps the old state. */
static void emit_actor_migrations(llvm::Module& module, const ActorDecl& actor) {
    if (actor.migrations.empty()) return;
    namespace img = atto::actor_image_v1;
    auto& context = module.getContext();
    auto* i64 = llvm::Type::getInt64Ty(context);
    auto* i32 = llvm::Type::getInt32Ty(context);
    auto* ptr = llvm::PointerType::getUnqual(context);
    const std::unordered_map<std::string, llvm::Value*> no_fields;
    const std::unordered_map<std::string, llvm::Function*> no_functions;
    auto* entry_type = llvm::StructType::get(context, {i64, i64, ptr, ptr});
    std::vector<llvm::Constant*> entries;
    std::vector<std::string> own;
    for (const auto& field : actor.fields) own.push_back(field.name);

    for (std::size_t n = 0; n < actor.migrations.size(); ++n) {
        const auto& block = actor.migrations[n];
        const std::string symbol = "atto_actor_" + actor.name + "_migrate_" + std::to_string(n);
        const auto& source = block.reverse ? own : block.header;
        const auto& target = block.reverse ? block.header : own;
        auto* run = llvm::Function::Create(llvm::FunctionType::get(i32, {ptr, ptr, i64, ptr, i64}, false),
            llvm::Function::InternalLinkage, symbol, module);
        run->addFnAttr(llvm::Attribute::NoUnwind);
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", run));
        auto* failed = llvm::BasicBlock::Create(context, "failed", run);
        auto* shaped = llvm::BasicBlock::Create(context, "shaped", run);
        b.CreateCondBr(b.CreateAnd(b.CreateICmpEQ(run->getArg(2), b.getInt64(source.size())),
                                   b.CreateICmpEQ(run->getArg(4), b.getInt64(target.size()))), shaped, failed);
        b.SetInsertPoint(failed);
        b.CreateRet(b.getInt32(1));
        b.SetInsertPoint(shaped);
        std::unordered_map<std::string, llvm::Value*> slots;
        for (std::size_t i = 0; i < source.size(); ++i)
            slots.emplace(source[i], b.CreateConstInBoundsGEP1_64(i64, run->getArg(1), i, source[i] + ".old"));
        RegionMoveLowering checked;
        checked.checked_failure = failed;
        checked.checked_division = true;
        std::unordered_map<std::string, llvm::Value*> built;
        for (const auto& write : block.writes)
            built.emplace(write.field, lower(*write.expression, b, i64, slots, no_fields, no_functions, &checked));
        for (std::size_t i = 0; i < target.size(); ++i) {
            llvm::Value* value = nullptr;
            std::int64_t literal = 0;
            if (const auto it = built.find(target[i]); it != built.end()) value = it->second;
            else if (const auto old = slots.find(target[i]);
                     old != slots.end() && !block.dropped.count(target[i])) value = b.CreateLoad(i64, old->second);
            else if (!block.reverse && img::upgrade_initializer(actor, actor.fields[i], literal))
                value = llvm::ConstantInt::getSigned(i64, literal);
            else throw std::runtime_error("invalid actor migration lowering");
            b.CreateStore(value, b.CreateConstInBoundsGEP1_64(i64, run->getArg(3), i, target[i] + ".new"));
        }
        b.CreateRet(b.getInt32(0));

        std::vector<llvm::Constant*> words;
        for (const auto& name : block.header) {
            words.push_back(llvm::ConstantInt::get(i64, img::fnv1a64(name)));
            words.push_back(llvm::ConstantInt::get(i64, img::type_tag(ScalarType::I64)));
        }
        auto* header_type = llvm::ArrayType::get(i64, words.size());
        auto* header = new llvm::GlobalVariable(module, header_type, true, llvm::GlobalValue::InternalLinkage,
            llvm::ConstantArray::get(header_type, words), symbol + ".header");
        header->setAlignment(llvm::Align(8));
        entries.push_back(llvm::ConstantStruct::get(entry_type, {
            llvm::ConstantInt::get(i64, block.reverse ? 1 : 0),
            llvm::ConstantInt::get(i64, block.header.size()), header, run}));
    }
    auto* list_type = llvm::ArrayType::get(entry_type, entries.size());
    auto* list = new llvm::GlobalVariable(module, list_type, true, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantArray::get(list_type, entries), "atto_actor_" + actor.name + "_migrate.entries");
    list->setAlignment(llvm::Align(8));
    auto* table_type = llvm::StructType::get(context, {i64, llvm::PointerType::getUnqual(context)});
    auto* table = new llvm::GlobalVariable(module, table_type, true, llvm::GlobalValue::ExternalLinkage,
        llvm::ConstantStruct::get(table_type, {llvm::ConstantInt::get(i64, entries.size()), list}),
        "atto_actor_" + actor.name + "_migrations_v1");
    table->setAlignment(llvm::Align(8));
}

static std::string emit_verified_llvm_ir_impl(const Program& source, bool wasm32_target,
                                  bool cortex_m_target,
                                  bool bounded_allocator_provider,
                                  const std::string& isolate_entry,
                                  bool actor_region_v1,
                                  const std::vector<CheckedSourceRoutineV1>& checked_routines,
                                  const std::vector<CheckedLogSiteV1>& checked_sites,
                                  bool tenant_vm_guest,
                                  const std::unordered_set<std::string>& interface_declarations,
                                  const char* hosted_linux_triple = nullptr, std::string* cfg_functions = nullptr,
                                  bool atto_scalar_actor_abi = false, bool print_strict_i64 = false,
                                  CoverageLowering* coverage = nullptr,
                                  std::string_view mcp_descriptor_payload = {}) {
    const bool bounded_scalar_recursion =
        source.bounded_guest_recursion &&
        require_native_guest_call_graph_bounded(source, true);
    if (bounded_scalar_recursion && (wasm32_target || cortex_m_target))
        throw std::runtime_error(
            "native recursive scalar frames require a host TLS carrier ABI");
    if (atto_scalar_actor_abi && (!wasm32_target || tenant_vm_guest || source.actors.size() != 1 ||
            cortex_m_target || bounded_allocator_provider || !isolate_entry.empty() || actor_region_v1 ||
            hosted_linux_triple || cfg_functions || !checked_routines.empty() || !checked_sites.empty() ||
            !interface_declarations.empty()))
        throw std::runtime_error("Atto scalar actor ABI requires one actor and isolated wasm32 lowering");
    for (const auto& fn : source.functions) {
        if (fn.bounded_actor_churn && (wasm32_target || cortex_m_target ||
                bounded_allocator_provider || !isolate_entry.empty() || actor_region_v1 ||
                tenant_vm_guest || hosted_linux_triple || cfg_functions ||
                !checked_routines.empty() || !checked_sites.empty() ||
                !interface_declarations.empty() || !valid_bounded_actor_churn_program(source, fn)))
            throw std::runtime_error("bounded actor churn requires checked ordinary native trusted-main lowering");
    }
    if (source.native_continuation) {
        if (wasm32_target || cortex_m_target || bounded_allocator_provider ||
                !isolate_entry.empty() || actor_region_v1 || tenant_vm_guest ||
                !checked_routines.empty() || !checked_sites.empty() ||
                !interface_declarations.empty() || hosted_linux_triple || cfg_functions)
            throw std::runtime_error("native channel task requires ordinary hosted AOT");
        return emit_native_continuation(*source.native_continuation);
    }
    if (hosted_linux_triple && (wasm32_target || cortex_m_target || bounded_allocator_provider ||
            tenant_vm_guest || !isolate_entry.empty() || actor_region_v1 ||
            !checked_routines.empty() || !checked_sites.empty() || !interface_declarations.empty()))
        throw std::runtime_error("hosted Linux cross target conflicts with unqualified lowering profile");
    for (const auto& fn : source.functions)
        for (const auto& binding : fn.locals)
            if (binding.native_box_i64 &&
                    (wasm32_target || cortex_m_target ||
                     !isolate_entry.empty() || tenant_vm_guest || hosted_linux_triple || sizeof(void*) != 8 ||
                     fn.name != "main" || !fn.parameters.empty()))
                throw std::runtime_error(
                    "ATTO_BOX_MAIN_V1_REJECT: Box<int> requires hosted native 64-bit main ABI");
    if (source.pointer_int_plan) {
        if (wasm32_target || cortex_m_target || bounded_allocator_provider ||
                tenant_vm_guest || hosted_linux_triple || !source.functions.empty() ||
                !source.actors.empty() || !source.classes.empty() ||
                !source.imports.empty())
            throw std::runtime_error(
                "Pointer<int> M2a nominal HIR only admits isolated host AOT");
        return pointer_int_aot::emit_verified_ir(*source.pointer_int_plan);
    }
    // Every compiler retains its own frontend and source map. This optional
    // LLVM-owned admission binds reviewed static IDs to the native typed
    // source function selector; no source ID is synthesized at runtime.
    // The caller must already have checked the registry's source-unit/build
    // provenance. No guest log-site or dynamic instrumentation is implied.
    std::unordered_map<std::string, std::string> routine_source_ids;
    if (!checked_routines.empty()) {
        // ModuleLoader may flatten imports into an independently renamed
        // callable and clear the Program.imports list. Without per-unit
        // provenance, a manifest for root.atto must never certify imported
        // function bodies as if they originated in root.atto. Fail closed on
        // both direct imports and compiler-qualified/imported symbols.
        const bool has_cross_unit_callables = std::any_of(
            source.functions.begin(), source.functions.end(),
            [](const Function& fn) {
                return fn.name.find('.') != std::string::npos ||
                    fn.name.rfind("__ores_module_", 0) == 0;
            });
        if (checked_routines.size() != source.functions.size() ||
            !source.imports.empty() || has_cross_unit_callables ||
            !source.actors.empty() || !source.generators.empty() ||
            !source.classes.empty()) {
            throw std::runtime_error(
                "checked source IDs require exact single-unit scalar function coverage");
        }
        std::unordered_set<std::string> unique_routine_ids;
        for (const auto& id : checked_routines) {
            telemetry::SourceId parsed{};
            if (!telemetry::parse_source_id(id.routine_id,
                                            telemetry::SourceKind::Routine, parsed)) {
                throw std::runtime_error("malformed native checked routine source ID");
            }
            if (!unique_routine_ids.insert(id.routine_id).second)
                throw std::runtime_error("duplicate cross-function native routine source ID");
            if (!routine_source_ids.emplace(
                    native_function_slot(id.symbol, id.arity), id.routine_id).second) {
                throw std::runtime_error("duplicate checked native routine source selector");
            }
        }
        for (const auto& fn : source.functions) {
            if (!routine_source_ids.count(native_function_slot(fn.name, fn.parameters.size()))) {
                throw std::runtime_error("checked source routine registry missing a native callable");
            }
            // The v1 manifest spells signatures as name(int,...):int.
            // Name/arity matching alone is insufficient: bool, String,
            // borrows and void methods can have the same selector. Never
            // associate such a different typed ABI with a reviewed rid_.
            const bool exact_int_parameters = std::all_of(
                fn.parameters.begin(), fn.parameters.end(),
                [](const Parameter& param) {
                    return param.mode == Parameter::Mode::Value &&
                        param.scalar_type == ScalarType::I64 &&
                        param.class_name.empty() &&
                        param.generic_type.empty() &&
                        param.pending_type_alias.empty() &&
                        param.sum_type.empty();
                });
            if (fn.returns_void || fn.return_type != ScalarType::I64 ||
                !fn.return_class.empty() || !fn.return_sum.empty() ||
                !fn.pending_return_type_alias.empty() ||
                !fn.generic_parameters.empty() || !fn.method_owner.empty() ||
                !exact_int_parameters) {
                throw std::runtime_error(
                    "checked source routine manifest requires exact int-only callable signature");
            }
        }
    }
    // Every lexical log.info literal is an actual compiler-owned site.
    // The temporary selector+literal key is only an exact admission witness;
    // source-controlled site_id is the persistent identity. Multiple calls
    // to the same literal in one routine are ambiguous in this v1 slice.
    auto log_key = [&](const std::string& symbol, std::size_t arity,
                       const std::string& message) {
        return native_function_slot(symbol, arity) + '\x1f' + message;
    };
    std::unordered_set<std::string> emitted_log_keys;
    std::function<void(const Function&, const Statement&)> scan_log_site;
    scan_log_site = [&](const Function& fn, const Statement& stmt) {
        if (stmt.kind == Statement::Kind::TelemetryLogInfo) {
            if (!emitted_log_keys.insert(log_key(
                    fn.name, fn.parameters.size(), stmt.telemetry_operation)).second)
                throw std::runtime_error("ambiguous repeated native log.info literal requires explicit site locator");
        }
        for (const auto& child : stmt.then_statements) scan_log_site(fn, child);
        for (const auto& child : stmt.else_statements) scan_log_site(fn, child);
    };
    // A guest binding named "log" must never be silently treated as the
    // compiler-owned logging intrinsic. Reject it even if it appears in a
    // nested lexical scope or later in the function: v1 does not yet track
    // all control-flow and shadowing provenance in the static-site table.
    std::function<bool(const Statement&)> shadows_log;
    shadows_log = [&](const Statement& stmt) -> bool {
        if ((stmt.branch_local && stmt.branch_local->name == "log") ||
            (stmt.kind == Statement::Kind::UsingTelemetrySpan &&
             stmt.receiver == "log")) return true;
        return std::any_of(stmt.then_statements.begin(), stmt.then_statements.end(), shadows_log)
            || std::any_of(stmt.else_statements.begin(), stmt.else_statements.end(), shadows_log);
    };
    for (const auto& fn : source.functions) {
        const auto prior = emitted_log_keys.size();
        for (const auto& stmt : fn.statements) scan_log_site(fn, stmt);
        if (emitted_log_keys.size() != prior &&
            (std::any_of(fn.parameters.begin(), fn.parameters.end(),
                    [](const Parameter& p) { return p.name == "log"; }) ||
             std::any_of(fn.locals.begin(), fn.locals.end(),
                    [](const LocalBinding& local) { return local.name == "log"; }) ||
             std::any_of(fn.statements.begin(), fn.statements.end(), shadows_log)))
            throw std::runtime_error(
                "native compiler logging intrinsic cannot be shadowed by guest log binding");
    }
    if (emitted_log_keys.size() != checked_sites.size()) {
        throw std::runtime_error("native log.info requires exact source-controlled site ID coverage");
    }
    if (checked_sites.size() > 4096) {
        throw std::runtime_error("native static log site budget exceeded");
    }
    std::unordered_map<std::string, CheckedLogSiteV1> native_log_sites;
    std::unordered_set<std::string> seen_site_ids;
    for (const auto& site : checked_sites) {
        telemetry::SourceId rid{}, sid{};
        if (!telemetry::parse_source_id(
                site.routine_id, telemetry::SourceKind::Routine, rid) ||
            !telemetry::parse_source_id(
                site.site_id, telemetry::SourceKind::Site, sid) ||
            !seen_site_ids.insert(site.site_id).second) {
            throw std::runtime_error("invalid or duplicate source-controlled native log site identity");
        }
        const auto fn_key = native_function_slot(site.symbol, site.arity);
        auto parent = routine_source_ids.find(fn_key);
        if (parent == routine_source_ids.end() ||
            parent->second != site.routine_id) {
            throw std::runtime_error("source log site does not belong to checked source routine");
        }
        const auto key = log_key(site.symbol, site.arity, site.message);
        if (!emitted_log_keys.count(key) ||
            !native_log_sites.emplace(key, site).second) {
            throw std::runtime_error("stale, conflicting or misbound native static log site");
        }
    }
    if (!checked_sites.empty() &&
        (wasm32_target || cortex_m_target || !source.actors.empty() ||
         !source.generators.empty() || !source.classes.empty() ||
         std::any_of(source.functions.begin(), source.functions.end(),
             [](const Function& fn) {
                 return fn.async_source_i64 || !fn.source_tasks.empty() ||
                     !fn.future_pipelines.empty() ||
                     !fn.ready_await_actor.empty() ||
                     !fn.done_await_actor.empty() ||
                     !fn.actor_actions.empty() || !fn.actor_spawns.empty() ||
                     !fn.actor_field_writes.empty();
             }))) {
        throw std::runtime_error(
            "native log.info v1 only supports hosted non-suspending scalar AOT");
    }
    for (const auto& fn : source.functions) if (fn.name == "abort") throw std::runtime_error("reserved native panic runtime symbol collision");
    for (const auto& fn : source.functions)
        if (fn.name.rfind("ores_record_", 0) == 0)
            throw std::runtime_error("reserved native record runtime symbol collision");
    for (const auto& fn : source.functions)
        if (fn.name.rfind("ores_string_", 0) == 0)
            throw std::runtime_error("reserved native string runtime symbol collision");
    for (const auto& fn : source.functions)
        if (fn.name.rfind("ores_native_telemetry_", 0) == 0)
            throw std::runtime_error("reserved native telemetry ABI symbol collision");
    // Never allow guest names to shadow the checked actor ID runtime ABI,
    // the actor-owned heap or compiler-emitted init/handler trampolines.
    // Else LLVM may silently rename one symbol and link a guest callable
    // in place of a trusted capability operation.
    for (const auto& fn : source.functions)
        if (fn.name.rfind("oreslang_source_actor_", 0) == 0 ||
                fn.name.rfind("ores_actor_i64_heap_", 0) == 0 ||
                fn.name.rfind("oreslang_actor_", 0) == 0)
            throw std::runtime_error(
                "reserved native checked source actor ABI symbol collision");

    // First OresVM entry is deliberately a one-function, pure scalar state
    // transition. Runtime-owned state is injected, never a mutable LLVM global.
    if (!isolate_entry.empty()) {
        if (wasm32_target || cortex_m_target || source.functions.size() != 1 ||
            !source.imports.empty() || !source.actors.empty() ||
            !source.classes.empty() || !source.generators.empty() ||
            !source.cooperative_loops.empty() || !source.sum_types.empty())
            throw std::runtime_error("isolate entry requires one native scalar function");
        const auto& fn = source.functions.front();
        if (fn.name != isolate_entry || fn.name == "main" ||
            fn.name == "ores_guest_entry" || !fn.exported || fn.native_internal ||
            fn.async_source_i64 || fn.returns_void || fn.return_type != ScalarType::I64 ||
            !fn.return_class.empty() || !fn.return_sum.empty() ||
            fn.parameters.size() != 2 || !fn.locals.empty() ||
            !fn.statements.empty() || !fn.early_returns.empty() ||
            !fn.actor_spawns.empty() || !fn.actor_sends.empty() ||
            !fn.actor_stops.empty() || !fn.actor_actions.empty() ||
            !fn.actor_field_writes.empty() || !fn.source_tasks.empty() ||
            !fn.future_pipelines.empty() || !fn.ready_await_actor.empty() ||
            !fn.done_await_actor.empty() || fn.scalar_while ||
            fn.caught_throw_value || !fn.method_owner.empty() ||
            !fn.result || !fn.generic_parameters.empty())
            throw std::runtime_error("isolate entry requires pure pub fnc (int,int): int");
        for (const auto& param : fn.parameters)
            if (param.mode != Parameter::Mode::Value ||
                param.scalar_type != ScalarType::I64 || !param.class_name.empty() ||
                !param.sum_type.empty() || !param.generic_type.empty())
                throw std::runtime_error("isolate entry requires i64 value arguments");
        const auto pure = [&](const auto& self, const Expression& expr) -> bool {
            using K = Expression::Kind;
            switch (expr.kind) {
                case K::Integer: return true;
                case K::Variable:
                    return expr.name == fn.parameters[0].name ||
                           expr.name == fn.parameters[1].name;
                case K::Negate: return expr.left && self(self, *expr.left);
                case K::Add: case K::Subtract: case K::Multiply:
                    return expr.left && expr.right && self(self, *expr.left) &&
                           self(self, *expr.right);
                default: return false;
            }
        };
        if (!pure(pure, *fn.result))
            throw std::runtime_error("isolate entry requires arithmetic-only result");
    }
    for (const auto& fn : source.functions)
        if (fn.name == "ores_guest_entry")
            throw std::runtime_error("reserved isolate ABI symbol collision");
    if (!source.imports.empty())
        throw std::runtime_error("unresolved native module imports cannot reach LLVM emission");
    // Compiler/runtime-only frame symbols carry trusted actor-turn authority.
    // Guest functions must not impersonate them or link against raw frame
    // tokens, including in scalar-only modules without declared actors.
    for (const auto& fn : source.functions)
        if (fn.name.compare(0, sizeof("oreslang_source_actor_frame_") - 1,
                            "oreslang_source_actor_frame_") == 0 ||
                fn.name == "oreslang_source_actor_spawn_planned_task_id")
            throw std::runtime_error("reserved native actor frame ABI symbol collision");

    for (const auto& actor : source.actors) {
        const auto& method = actor.on_message;
        if ((actor.claims_http_exchange && actor.ingress != ActorIngress::MailString) ||
                (!actor.claims_http_exchange &&
                    (!actor.http_body_binding.empty() || !actor.http_header_writes.empty() || actor.http_response)) ||
                actor.http_header_writes.size() > 32)
            throw std::runtime_error("invalid native HTTP actor claim plan");
        if (actor.canonical_receive() &&
                (wasm32_target || cortex_m_target || tenant_vm_guest))
            throw std::runtime_error(
                "NATIVE_ACTOR_INGRESS_UNSUPPORTED: native actor receive/private abstract slots unsupported: native ActorMail receive requires the hosted DATA mailbox");
        if (actor.hosted_socket_deadline_ns) {
            if (wasm32_target || cortex_m_target || tenant_vm_guest)
                throw std::runtime_error(
                    "NATIVE_HOST_SOCKET_TARGET_UNSUPPORTED: socket read requires the hosted native scheduler");
            if (actor.canonical_receive() || method.parameters.size() != 1 ||
                    !method.source_tasks.empty() || !method.actor_task_await_name.empty() ||
                    !method.locals.empty() || !method.actor_field_writes.empty() ||
                    *actor.hosted_socket_deadline_ns == std::numeric_limits<std::uint64_t>::max())
                throw std::runtime_error("invalid hosted socket read plan");
            if (!actor.hosted_socket_result_binding.empty() &&
                    (!method.result || closed_recur_operand(*method.result,
                        {actor.hosted_socket_result_binding}) != ScalarType::I64))
                throw std::runtime_error("invalid hosted socket read continuation");
            for (const auto& fn : source.functions)
                for (const auto& spawn : fn.actor_spawns)
                    if (spawn.actor_type == actor.name)
                        throw std::runtime_error(
                            "NATIVE_HOST_SOCKET_SPAWN_DENIED: actor requires a trusted host socket grant");
        }
        if (actor.ingress == ActorIngress::MailString) {
            if (method.parameters.size() != 1 || method.parameters.front().scalar_type != ScalarType::String)
                throw std::runtime_error("invalid native ActorMail<String> receiver signature");
            for (const auto& fn : source.functions)
                for (const auto& spawn : fn.actor_spawns)
                    if (spawn.actor_type == actor.name)
                        throw std::runtime_error("NATIVE_ACTOR_STRING_SOURCE_SEND_UNSUPPORTED: String receive requires the checked hosted DATA adapter");
        }
        if (!method.actor_task_await_name.empty() || !method.source_tasks.empty()) {
            if (wasm32_target || cortex_m_target || tenant_vm_guest)
                throw std::runtime_error(
                    "ATTO_TASK_E_ACTOR_LOWERING_PENDING: actor-owned task/await requires the hosted native TASK/WAKE scheduler");
            if (method.actor_task_await_name.empty() || method.source_tasks.size() != 1 ||
                    !method.source_tasks.front().awaited || !method.source_tasks.front().result ||
                    method.source_tasks.front().name != method.actor_task_await_name ||
                    method.source_tasks.front().steps.size() > ORES_SOURCE_ACTOR_TASK_MAX_STEPS ||
                    !method.locals.empty() || !method.actor_field_writes.empty())
                throw std::runtime_error("invalid typed native actor task plan");
        }
        if (actor.max_actor_threads != MaxActorThreads::LOW) {
            throw std::runtime_error("parallel actor LLVM lowering requires compiler-proven per-turn actor state isolation");
        }
    }
    // The scalar bootstrap emitter lowers ordinary statements and actor
    // actions in distinct phases. Even if a future frontend or staged AST
    // admits mixed operations, this backend must not silently reorder them.
    for (const auto& fn : source.functions) {
        validate_actor_send_order(fn);
        const bool actor_bootstrap = !fn.actor_spawns.empty() ||
            !fn.actor_actions.empty() || !fn.actor_sends.empty() ||
            !fn.actor_stops.empty() || !fn.ready_await_actor.empty() ||
            !fn.done_await_actor.empty();
        if (actor_bootstrap && (!fn.statements.empty() || !fn.early_returns.empty()))
            throw std::runtime_error(
                "native actor bootstrap mixed statement/action ordering requires checked lowering");
    }

    if (wasm32_target && cortex_m_target) throw std::runtime_error("conflicting LLVM target selectors");
    if (source.functions.size() == 1 && source.functions.front().scalar_while) {
        if (wasm32_target || hosted_linux_triple || !source.classes.empty() || !source.actors.empty())
            throw std::runtime_error("experimental scalar loop unsupported target/owners");
        return emit_scalar_while_frame_llvm_ir(*source.functions.front().scalar_while);
    }
    llvm::LLVMContext context;
    // A bounded, import-free Wasm guest may lower ONE synchronous actor.
    // Its state lives in private Wasm globals owned by exactly one Worker.
    // Native scheduler, ActorRef, suspension and supervisor APIs remain gated.
    if (tenant_vm_guest && !wasm32_target)
        throw std::runtime_error("the tenant VM guest ABI requires --target=wasm32");
    if (wasm32_target) {
        // The tenant VM ABI has one Wasm instance per actor, as this one does, and a kind per actor
        // type, so a module can hold several. Its host carries spawn, send and stop.
        if (source.actors.size() > 1 && !tenant_vm_guest)
            throw std::runtime_error("wasm32 actor guest supports one actor per instance");
        for (const auto& actor : source.actors) {
            if (actor.fields.empty() || actor.fields.size() > 16)
                throw std::runtime_error("wasm32 actor guest requires 1..16 scalar fields");
            if (actor.on_message.parameters.size() != 1 || !actor.on_message.result ||
                actor.on_message.returns_void || !actor.on_message.statements.empty() ||
                !actor.on_message.locals.empty() || !actor.on_message.early_returns.empty())
                throw std::runtime_error("wasm32 actor guest requires synchronous scalar handler");
        }
        for (const auto& cls : source.classes)
            for (const auto& field : cls.fields)
                if (field.int_array)
                    throw std::runtime_error("wasm32 class Array<int> owned fields are not implemented");
        for (const auto& fn : source.functions) {
            // A host-only caught-i64 CFG is not a certified wasm guest
            // exception ABI, even if an LLVM optimizer could emit its blocks.
            if (fn.caught_throw_value)
                throw std::runtime_error("wasm32 native caught-throw guest unsupported");
            if (!fn.actor_field_writes.empty() ||
                (!tenant_vm_guest && (!fn.actor_spawns.empty() || !fn.actor_sends.empty() || !fn.actor_stops.empty())))
                throw std::runtime_error("wasm32 actor operations are not implemented");
            // A turn cannot suspend in a tenant VM, so these have no lowering there yet.
            if (!fn.ready_await_actor.empty() || !fn.done_await_actor.empty() || !fn.ready_future_name.empty())
                throw std::runtime_error("wasm32 actor await is not implemented");
            if (!fn.source_tasks.empty() || !fn.future_pipelines.empty())
                throw std::runtime_error(
                    "wasm32 source Task/Future scheduler runtime is not implemented");
            for (const auto& local : fn.locals) {
                // Preserve the native heap-owned diagnostic independently
                // of array-backed ownership rejection.
                if (local.heap_owned)
                    throw std::runtime_error("wasm32 native heap-owned regions are not implemented");
                if (local.int_array && !bounded_allocator_provider)
                    throw std::runtime_error(
                        "wasm32 Array<int> requires an explicit allocator provider");
            }
        }
    }
    // Native C entrypoints return i32; Oreslang int remains an internal i64.
    // Qualified module.main retains its exported guest symbol and gains a wrapper.
    // Browser Wasm is deliberately excluded: it has a separate host entry ABI.
    constexpr const char* guest_main_symbol = "__oreslang_guest_main";
    const auto main_it = std::find_if(source.functions.begin(), source.functions.end(),
        [](const Function& fn) { return fn.name == "main"; });
    const bool native_main = !wasm32_target && !cortex_m_target &&
        main_it != source.functions.end();
    if (print_strict_i64 && (!native_main || main_it->returns_void ||
            !main_it->parameters.empty() || !isolate_entry.empty() || actor_region_v1 ||
            tenant_vm_guest || bounded_allocator_provider))
        throw std::runtime_error("E_VERIFY_UNSUPPORTED: full-width result requires hosted scalar main");
    bool string_runtime = false, record_runtime = !source.sum_types.empty(), iteration_runtime = false;
    unsigned console_mask = 0;
    bool array_owners = false;
    const NativeClassLayouts layouts(source);
    std::unordered_map<std::string, ClassDecl> flat_classes;
    for (const auto& cls : source.classes) flat_classes.emplace(cls.name, native_flat_class(cls, layouts));
    auto class_owns_arrays = [&](const std::string& name) {
        return flat_classes.count(name) && layouts.at(name).owns_arrays;
    };
    auto class_owns_result = [&](const std::string& name) {
        return flat_classes.count(name) && layouts.requires_owned_result(name);
    };
    for (const auto& type : source.sum_types)
        if (type.value_type == ScalarType::String || (type.kind == NativeSumType::Kind::Result && type.error_type == ScalarType::String)) string_runtime = true;
    const bool owning_result_runtime = std::any_of(source.functions.begin(), source.functions.end(),
        [&](const Function& f) { return class_owns_result(f.return_class); });
    std::function<void(const Expression*)> scan_string = [&](const Expression* e) {
        if (!e) return;
        if (e->kind == Expression::Kind::RecordConstruct && !class_owns_result(e->name)) record_runtime = true;
        if (e->kind == Expression::Kind::String || e->resolved_type == ScalarType::String) string_runtime = true;
        if (e->kind == Expression::Kind::Console) {
            string_runtime = true;
            console_mask |= e->console_target == Expression::ConsoleTarget::Stdout ? 1u : 2u;
        }
        scan_string(e->left.get()); scan_string(e->right.get()); scan_string(e->condition.get());
        scan_string(e->condition_lhs.get()); scan_string(e->condition_rhs.get());
        scan_string(e->when_true.get()); scan_string(e->when_false.get());
        for (const auto& arg : e->arguments) scan_string(arg.get());
    };
    // `self.items = take! xs`, where self (or another parameter) is the
    // caller's object: the caller must reread that array handle afterwards.
    const bool replaces_lent_arrays = std::any_of(source.functions.begin(), source.functions.end(), [&](const Function& fn) {
        std::function<bool(const Statement&)> replaces = [&](const Statement& s) {
            if (s.kind == Statement::Kind::FieldWrite)
                for (const auto& parameter : fn.parameters) if (parameter.name == s.receiver)
                    for (const auto& cls : source.classes) if (cls.name == parameter.class_name)
                        for (const auto& field : cls.fields) if (field.int_array && field.name == s.field) return true;
            return std::any_of(s.then_statements.begin(), s.then_statements.end(), replaces) ||
                std::any_of(s.else_statements.begin(), s.else_statements.end(), replaces);
        };
        return std::any_of(fn.statements.begin(), fn.statements.end(), replaces);
    });
    // Confine the internal status-return experiment to an ordered-owner
    // compilation unit; keep the established ABI for unrelated modules.
    std::function<bool(const Statement&)> has_ordered_owner = [&](const Statement& s) {
        return (s.kind == Statement::Kind::ScopedLocal && s.branch_local->explicit_factory_take &&
                class_owns_arrays(s.branch_local->class_name)) ||
            std::any_of(s.then_statements.begin(), s.then_statements.end(), has_ordered_owner) ||
            std::any_of(s.else_statements.begin(), s.else_statements.end(), has_ordered_owner);
    };
    const bool ordered_owner_status = std::any_of(source.functions.begin(), source.functions.end(),
        [&](const Function& fn) {
            return std::any_of(fn.statements.begin(), fn.statements.end(), has_ordered_owner);
        });
    std::unordered_set<std::string> status_results;
    if (ordered_owner_status) {
        for (const auto& fn : source.functions) {
            if (!class_owns_arrays(fn.return_class)) continue;
            // The status convention is not an exported ABI. No effects
            // after result transfer: a failure must imply no publication.
            // Such a factory keeps the ordinary ABI and ends the program itself.
            if ((fn.exported && !fn.native_internal) || fn.foreign_import ||
                std::any_of(fn.statements.begin(), fn.statements.end(), [](const Statement& s) {
                    return s.kind == Statement::Kind::Defer;
                }) || !fn.caught_throw_defers.empty()) continue;
            status_results.insert(native_function_slot(fn.name, fn.parameters.size()));
        }
    }
    std::function<void(const Statement&)> scan_statement = [&](const Statement& s) {
        if (s.branch_local && s.branch_local->explicit_factory_take &&
                class_owns_arrays(s.branch_local->class_name) && (wasm32_target || cortex_m_target || bounded_allocator_provider ||
                 tenant_vm_guest || actor_region_v1 || !isolate_entry.empty()))
            throw std::runtime_error("E_ORDERED_OWNER_PROFILE: requires hosted native scoped cleanup");
        if (s.branch_local && s.branch_local->int_array) {
            array_owners = true;
            if (wasm32_target)
                throw std::runtime_error("wasm32 scoped array owners require allocator-provider scope qualification");
            if (s.branch_local->array_element_type == ScalarType::String) string_runtime = true;
            if (!s.branch_local->array_record_class.empty()) record_runtime = true;
        }
        if (s.kind == Statement::Kind::ForEach || s.kind == Statement::Kind::ForIndex)
            iteration_runtime = true;
        scan_string(s.expression.get()); scan_string(s.condition.get());
        scan_string(s.loop_step.get());
        scan_string(s.condition_lhs.get()); scan_string(s.condition_rhs.get());
        if (s.branch_local) scan_string(s.branch_local->initializer.get());
        for (const auto& child : s.then_statements) scan_statement(child);
        for (const auto& child : s.else_statements) scan_statement(child);
    };
    auto scan_function = [&](const Function& fn) {
        if (!fn.return_class.empty() && !class_owns_result(fn.return_class)) record_runtime = true;
        if (fn.return_type == ScalarType::String) string_runtime = true;
        for (const auto& p : fn.parameters) {
            if (p.scalar_type == ScalarType::String ||
                    (p.int_array && p.array_element_type == ScalarType::String)) string_runtime = true;
            if (p.int_array) array_owners = true;
            if (!p.array_record_class.empty()) record_runtime = true;
        }
        for (const auto& local : fn.locals) {
            if (local.int_array) array_owners = true;
            if (!local.array_record_class.empty() || (local.record_view && !class_owns_result(local.class_name))) record_runtime = true;
            if (local.int_array && local.array_element_type == ScalarType::String) string_runtime = true;
            scan_string(local.initializer.get());
            for (const auto& arg : local.constructor_arguments) scan_string(arg.get());
        }
        for (const auto& s : fn.statements) scan_statement(s);
        for (const auto& g : fn.early_returns) {
            scan_string(g.condition.get()); scan_string(g.lhs.get()); scan_string(g.rhs.get()); scan_string(g.result.get());
        }
        for (const auto& s : fn.caught_throw_defers) scan_statement(s);
        for (const auto& s : fn.actor_sends) scan_string(s.payload.get());
        for (const auto& w : fn.actor_field_writes) scan_string(w.expression.get());
        scan_string(fn.caught_throw_value.get());
        scan_string(fn.result.get());
    };
    for (const auto& fn : source.functions) scan_function(fn);
    for (const auto& cls : source.classes) for (const auto& field : cls.fields) {
        if (field.int_array) array_owners = true;
        if (field.int_array && field.array_element_type == ScalarType::String) string_runtime = true;
        if (!field.array_record_class.empty()) record_runtime = true;
        if (field.scalar_type == ScalarType::String) string_runtime = true;
        scan_string(field.initializer_expression.get());
    }
    for (const auto& actor : source.actors) {
        for (const auto& field : actor.fields) scan_string(field.initializer.get());
        for (const auto& header : actor.http_header_writes) {
            scan_string(header.name.get());
            scan_string(header.value.get());
        }
        if (actor.http_response) {
            scan_string(actor.http_response->status.get());
            scan_string(actor.http_response->content_type.get());
            scan_string(actor.http_response->body.get());
        }
        scan_function(actor.on_message);
        if (actor.on_start) scan_function(*actor.on_start);
    }
    if (string_runtime || record_runtime || owning_result_runtime || iteration_runtime) {
        // Hosted adapters open one String region per checked DATA turn.
        // Record/array ownership and console output require separate turn ABIs.
        const bool actor_string_region = !native_main && !source.actors.empty() &&
            !console_mask && !record_runtime && !owning_result_runtime && !iteration_runtime && !array_owners &&
            std::all_of(source.actors.begin(), source.actors.end(),
                [](const ActorDecl& actor) { return actor.ingress == ActorIngress::MailString; });
        if ((!actor_string_region && (!native_main || !source.actors.empty())) ||
                std::any_of(source.functions.begin(), source.functions.end(),
                [](const Function& f) {
                    return !f.ready_await_actor.empty() || f.caught_throw_value ||
                        f.scalar_while || !f.source_tasks.empty() ||
                        !f.future_pipelines.empty();
                }))
            throw std::runtime_error(string_runtime
                ? "native strings currently require a synchronous host main region without actors, suspension or exception frames"
                : "native records/owning results currently require a synchronous host main region without actors, suspension or exception frames");
    }
    std::uint32_t actor_region_slots = 0;
    std::uint32_t actor_region_stride = 8;
    if (actor_region_v1) {
        if (!native_main || !source.actors.empty())
            throw std::runtime_error("actor-region-v1 requires a synchronous native main without actors");
        for (const auto& function : source.functions) {
            if (!function.return_class.empty() ||
                std::any_of(function.parameters.begin(), function.parameters.end(),
                    [](const Parameter& parameter) { return !parameter.class_name.empty(); }))
                throw std::runtime_error(
                    "actor-region-v1 forbids class-valued function parameters and returns");
            if (&function != &*main_it &&
                std::any_of(function.locals.begin(), function.locals.end(),
                    [](const LocalBinding& local) { return !local.class_name.empty(); }))
                throw std::runtime_error(
                    "actor-region-v1 forbids class owners outside native main/0");
        }
        for (const auto& local : main_it->locals) {
            if (local.class_name.empty()) continue;
            if (!local.new_class || local.record_view || local.move_class ||
                !local.move_source.empty() || local.heap_owned || local.int_array ||
                !local.constructor_arguments.empty() || local.owner_mutable ||
                local.field_mutable)
                throw std::runtime_error(
                    "actor-region-v1 direct codegen requires fresh immutable class owners");
            ++actor_region_slots;
            const auto cls = std::find_if(source.classes.begin(), source.classes.end(),
                [&](const ClassDecl& candidate) { return candidate.name == local.class_name; });
            if (cls == source.classes.end())
                throw std::runtime_error("actor-region-v1 local has no resolved class layout");
            if (!cls->methods.empty() || cls->explicit_constructor ||
                !cls->constructor_parameters.empty() ||
                cls->fields.empty() || cls->fields.size() > 16)
                throw std::runtime_error(
                    "actor-region-v1 direct codegen requires 1..16 fields and no methods or explicit constructor");
            for (const auto& field : cls->fields) {
                const auto* initial = field.initializer_expression.get();
                if (!field.final_field || field.mutable_referent || field.int_array ||
                    !field.class_name.empty() || !field.sum_type.empty() ||
                    field.constructor_argument || field.scalar_type == ScalarType::String ||
                    !initial ||
                    (initial->kind != Expression::Kind::Integer &&
                     initial->kind != Expression::Kind::Boolean) ||
                    initial->left || initial->right || initial->condition ||
                    initial->condition_lhs || initial->condition_rhs ||
                    initial->when_true || initial->when_false ||
                    !initial->arguments.empty() || !initial->argument_names.empty() ||
                    initial->type_arguments_present || !initial->type_arguments.empty())
                    throw std::runtime_error(
                        "actor-region-v1 direct codegen requires immutable literal scalar defaults");
            }
            actor_region_stride = std::max(actor_region_stride,
                static_cast<std::uint32_t>(cls->fields.size() * sizeof(std::int64_t)));
        }
        if (!actor_region_slots || actor_region_slots > 4096u ||
            actor_region_stride > 1024u * 1024u)
            throw std::runtime_error("actor-region-v1 requires 1..4096 bounded class owners");
        std::function<void(const Statement&)> reject_branch_owner =
            [&](const Statement& statement) {
                if (statement.branch_local && !statement.branch_local->class_name.empty())
                    throw std::runtime_error(
                        "actor-region-v1 rejects branch-scoped class owners");
                for (const auto& child : statement.then_statements)
                    reject_branch_owner(child);
                for (const auto& child : statement.else_statements)
                    reject_branch_owner(child);
            };
        for (const auto& function : source.functions)
            for (const auto& statement : function.statements)
                reject_branch_owner(statement);
    }
    if (native_main) {
        if (!main_it->parameters.empty())
            throw std::runtime_error("native main() must have zero arguments");
        if (source.module.empty() && std::any_of(source.functions.begin(), source.functions.end(),
                [](const Function& fn) { return fn.name == "__oreslang_guest_main"; }))
            throw std::runtime_error("reserved native entrypoint symbol collision");
    }
    llvm::Module module("oreslang-source", context);
    coverage_v1::Probes probes(module, coverage ? coverage->counters : 0);
    // The wasm32 environment is an explicit code-generation target. This
    // emits verified, target-marked IR; object/linking remains in oreslang-wasm.
    // Never infer browser capabilities from the target triple alone.
    if (cortex_m_target) {
        // Experimental Cortex-M3 native ABI: scalar i64 functions, no OS wrapper.
        const auto profile = TargetAbi::parse("thumbv7m-none-eabi");
        if (!profile.experimental_cortexm_ir())
            throw std::runtime_error("Cortex-M IR emission is not admitted");
#if LLVM_VERSION_MAJOR >= 21
        module.setTargetTriple(llvm::Triple(std::string(profile.triple())));
#else
        module.setTargetTriple(std::string(profile.triple()));
#endif
        module.setDataLayout("e-m:e-p:32:32-Fi8-i64:64-v128:64:128-a:0:32-n32-S64");
        if (module.getDataLayout().getPointerSizeInBits(0) != 32 ||
            !module.getDataLayout().isLittleEndian())
            throw std::runtime_error("Cortex-M ABI/data layout mismatch");
    }
    if (wasm32_target) {
        const auto profile = TargetAbi::parse("wasm32-unknown-unknown");
        if (!profile.experimental_wasm32_ir())
            throw std::runtime_error("wasm32 target profile is not enabled");
#if LLVM_VERSION_MAJOR >= 21
        module.setTargetTriple(llvm::Triple(std::string(profile.triple())));
#else
        module.setTargetTriple(std::string(profile.triple()));
#endif
        module.setDataLayout("e-m:e-p:32:32-i64:64-n32:64-S128");
        const auto& actual = module.getDataLayout();
        if (actual.getPointerSizeInBits(0) != profile.pointer_bits()
                || actual.isLittleEndian() != (profile.endian() == "little"))
            throw std::runtime_error("wasm32 target ABI/data layout mismatch");
    }
    if (hosted_linux_triple) {
        // Same IR as the host target, stamped for another hosted Linux machine.
        // The guest heap word stays 32-bit on every one of these (Offset32).
        if (wasm32_target || cortex_m_target || tenant_vm_guest || bounded_allocator_provider)
            throw std::runtime_error("hosted Linux cross target conflicts with another target selector");
        const auto profile = TargetAbi::parse(hosted_linux_triple);
        if (!profile.experimental_hosted_linux_ir() && !profile.experimental_android_aarch64_scalar_ir())
            throw std::runtime_error("target has no hosted Linux IR lowering");
#if LLVM_VERSION_MAJOR >= 21
        module.setTargetTriple(llvm::Triple(std::string(profile.triple())));
#else
        module.setTargetTriple(std::string(profile.triple()));
#endif
        module.setDataLayout(std::string(profile.data_layout()));
        const auto& actual = module.getDataLayout();
        if (actual.getPointerSizeInBits(0) != profile.pointer_bits()
                || actual.isLittleEndian() != (profile.endian() == "little"))
            throw std::runtime_error("hosted Linux target ABI/data layout mismatch");
    }
    auto* i64 = llvm::Type::getInt64Ty(context);
    llvm::Type* i32 = llvm::Type::getInt32Ty(context);
    llvm::GlobalVariable* guest_frame_depth = nullptr;
    llvm::GlobalVariable* guest_frame_exhausted = nullptr;
    if (bounded_scalar_recursion) {
        // Each physical OS carrier has independent budget state. These globals
        // are NOT physical actor stacks and NOT proof of recoverable SIGSEGV.
        guest_frame_depth = new llvm::GlobalVariable(
            module, i64, false, llvm::GlobalValue::InternalLinkage,
            llvm::ConstantInt::get(i64, 0), "__atto_guest_depth");
        guest_frame_depth->setThreadLocal(true);
        guest_frame_exhausted = new llvm::GlobalVariable(
            module, llvm::Type::getInt1Ty(context), false,
            llvm::GlobalValue::InternalLinkage,
            llvm::ConstantInt::getFalse(context), "__atto_guest_exhausted");
        guest_frame_exhausted->setThreadLocal(true);

        // Stable read-only out-of-band status ABI. A normal guest can return
        // integer 75; actor adapters MUST check this flag rather than
        // conflating a user value/OS status with resource exhaustion.
        auto* read_status = llvm::Function::Create(
            llvm::FunctionType::get(i32, false),
            llvm::Function::ExternalLinkage,
            "__atto_guest_frame_exhausted_status", module);
        llvm::IRBuilder<> check(llvm::BasicBlock::Create(
            context, "entry", read_status));
        llvm::Value* exhausted = check.CreateLoad(
            llvm::Type::getInt1Ty(context), guest_frame_exhausted);
        check.CreateRet(check.CreateZExt(exhausted, i32));
    }
    llvm::Type* loan_ptr = native_pointer_type(context, i64);
    // LLVM 18 removed Type::getInt8PtrTy. Use opaque address-space-zero
    // pointers on modern LLVM while preserving pre-18 typed-pointer support.
#if LLVM_VERSION_MAJOR >= 18
    llvm::Type* native_ptr = llvm::PointerType::get(context, 0);
#else
    llvm::Type* native_ptr = llvm::Type::getInt8PtrTy(context);
#endif
    // The test-only native owned-int experiment must never leak declarations
    // or allocations into ordinary int code. Resolve the ABI only when a
    // program actually contains a gated experimental heap-owned local.
    // AOT scoped probes remain dormant unless trusted native host control
    // explicitly enables them. Only hosted LLVM targets have the bounded,
    // C11 thread-local telemetry ABI; freestanding/Wasm must fail closed.
    std::function<bool(const Statement&)> has_native_scope =
        [&](const Statement& statement) -> bool {
            return statement.kind == Statement::Kind::UsingTelemetrySpan
                || std::any_of(statement.then_statements.begin(),
                               statement.then_statements.end(), has_native_scope)
                || std::any_of(statement.else_statements.begin(),
                               statement.else_statements.end(), has_native_scope);
        };
    const bool has_native_telemetry = std::any_of(
        source.functions.begin(), source.functions.end(),
        [&](const Function& fn) {
            return std::any_of(fn.statements.begin(), fn.statements.end(),
                               has_native_scope);
        });
    if (has_native_telemetry && (wasm32_target || cortex_m_target))
        throw std::runtime_error(
            "native telemetry span runtime currently supports only hosted LLVM AOT");
    llvm::FunctionCallee telemetryBegin, telemetryEnd;
    if (has_native_telemetry) {
        telemetryBegin = module.getOrInsertFunction(
            "ores_native_telemetry_span_begin",
            llvm::FunctionType::get(i64, {native_ptr, i64}, false));
        telemetryEnd = module.getOrInsertFunction(
            "ores_native_telemetry_span_end",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false));
    }
    llvm::FunctionCallee telemetryLog;
    if (!checked_sites.empty()) {
        telemetryLog = module.getOrInsertFunction(
            "ores_native_telemetry_log_info",
            llvm::FunctionType::get(i32, {i64, i64, i64, i64, native_ptr, i64}, false));
    }
    const bool has_source_tasks = std::any_of(
        source.functions.begin(), source.functions.end(),
        [](const Function& fn) {
            return !fn.source_tasks.empty() || !fn.future_pipelines.empty();
        });
    llvm::FunctionCallee taskStart, taskAwait, taskShutdown;
    if (has_source_tasks) {
        taskStart = module.getOrInsertFunction(
            "oreslang_source_task_start_i64",
            llvm::FunctionType::get(native_ptr, {native_ptr}, false));
        taskAwait = module.getOrInsertFunction(
            "oreslang_source_task_await_i64",
            llvm::FunctionType::get(i64, {native_ptr}, false));
        taskShutdown = module.getOrInsertFunction(
            "oreslang_source_task_runtime_shutdown",
            llvm::FunctionType::get(i32, {}, false));
    }

    const bool has_region_bindings = std::any_of(source.functions.begin(), source.functions.end(),
        [](const Function& fn) {
            return std::any_of(fn.locals.begin(), fn.locals.end(),
                [](const LocalBinding& binding) { return binding.heap_owned; });
        });
    llvm::FunctionCallee actorRegionGuestBegin, actorRegionGuestAlloc;
    llvm::FunctionCallee actorRegionGuestRead, actorRegionGuestWrite;
    llvm::FunctionCallee actorRegionGuestDrop, actorRegionGuestEnd;
    if (actor_region_v1) {
        auto* voidTy = llvm::Type::getVoidTy(context);
        auto* i32 = llvm::Type::getInt32Ty(context);
        actorRegionGuestBegin = module.getOrInsertFunction(
            "ores_actor_region_guest_v1_begin",
            llvm::FunctionType::get(voidTy, {i32, i32, i32}, false));
        actorRegionGuestAlloc = module.getOrInsertFunction(
            "ores_actor_region_guest_v1_alloc",
            llvm::FunctionType::get(i32, {i32}, false));
        actorRegionGuestRead = module.getOrInsertFunction(
            "ores_actor_region_guest_v1_read_i64",
            llvm::FunctionType::get(i64, {i32, i32}, false));
        actorRegionGuestWrite = module.getOrInsertFunction(
            "ores_actor_region_guest_v1_write_i64",
            llvm::FunctionType::get(voidTy, {i32, i32, i64}, false));
        actorRegionGuestDrop = module.getOrInsertFunction(
            "ores_actor_region_guest_v1_drop",
            llvm::FunctionType::get(voidTy, {i32}, false));
        actorRegionGuestEnd = module.getOrInsertFunction(
            "ores_actor_region_guest_v1_end",
            llvm::FunctionType::get(voidTy, {}, false));
    }

    llvm::FunctionCallee regionOpen, regionNew, regionRead, regionDrop, regionClose;
    if (has_region_bindings) {
        regionOpen = module.getOrInsertFunction("oreslang_owned_i64_region_open",
            llvm::FunctionType::get(native_ptr, {i64}, false));
        regionNew = module.getOrInsertFunction("oreslang_owned_i64_region_new",
            llvm::FunctionType::get(i64, {native_ptr, i64}, false));
        regionRead = module.getOrInsertFunction("oreslang_owned_i64_region_read",
            llvm::FunctionType::get(i64, {native_ptr, i64}, false));
        regionDrop = module.getOrInsertFunction("oreslang_owned_i64_region_drop",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {native_ptr, i64}, false));
        regionClose = module.getOrInsertFunction("oreslang_owned_i64_region_close",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {native_ptr}, false));
    }

    // Emit declarations only for functions that actually own Array<int>
    // locals. Opaque, unique handles are never exposed as guest values.
    std::function<bool(const Statement&)> contains_scoped_array = [&](const Statement& stmt) {
        return (stmt.kind == Statement::Kind::ScopedLocal &&
                    (stmt.branch_local->int_array || stmt.branch_local->explicit_factory_take)) ||
            std::any_of(stmt.then_statements.begin(), stmt.then_statements.end(), contains_scoped_array) ||
            std::any_of(stmt.else_statements.begin(), stmt.else_statements.end(), contains_scoped_array);
    };
    const bool has_array_bindings = array_owners || std::any_of(source.classes.begin(), source.classes.end(), [&](const ClassDecl& cls) {
        return layouts.at(cls.name).owns_arrays;
    }) || std::any_of(source.functions.begin(), source.functions.end(),
        [&](const Function& fn) {
            return std::any_of(fn.statements.begin(), fn.statements.end(), contains_scoped_array) || std::any_of(fn.locals.begin(), fn.locals.end(),
                [&](const LocalBinding& b) {
                    if (b.int_array) return true;
                    if (!b.new_class) return false;
                    const auto cls = std::find_if(source.classes.begin(), source.classes.end(),
                        [&](const ClassDecl& candidate) { return candidate.name == b.class_name; });
                    return cls != source.classes.end() &&
                        std::any_of(cls->fields.begin(), cls->fields.end(),
                            [](const ClassField& fld) { return fld.int_array; });
                });
        });
    llvm::FunctionCallee arrayOpen, arrayOpenWithLimit, arrayNew, arrayAdd, arrayGet, arraySet,
                         arrayClear, arrayReserve, arrayLength, arrayDrop, arrayClose, arrayAbort,
                         arrayPrepareFilledMany, arrayCommitMany, arrayTransferMany, arrayUnhandled;
    // An owning element can contain multiple child-array places, which all
    // count against the destination's region slot quota. Select the bounded
    // hosted nested-collection region profile structurally, preserving the
    // legacy 64-place ABI and element budget for flat/embedded programs.
    const bool nested_collection_region = !wasm32_target && !cortex_m_target &&
        std::any_of(source.classes.begin(), source.classes.end(), [&](const ClassDecl& cls) {
            return std::any_of(cls.fields.begin(), cls.fields.end(), [&](const ClassField& field) {
                return !field.array_record_class.empty() && layouts.at(field.array_record_class).owns_arrays;
            });
        });
    if (has_array_bindings) {
        auto* voidTy = llvm::Type::getVoidTy(context);
        auto* i32 = llvm::Type::getInt32Ty(context);
        arrayOpen = module.getOrInsertFunction("oreslang_int_array_try_region_open",
            llvm::FunctionType::get(i32, {native_pointer_type(context, native_ptr)}, false));
        if (nested_collection_region) arrayOpenWithLimit = module.getOrInsertFunction("oreslang_int_array_try_region_open_with_limit",
            llvm::FunctionType::get(i32, {i64, native_pointer_type(context, native_ptr)}, false));
        arrayNew = module.getOrInsertFunction("oreslang_int_array_try_new",
            llvm::FunctionType::get(i32, {native_ptr, loan_ptr}, false));
        arrayTransferMany = module.getOrInsertFunction("oreslang_int_array_try_transfer_many",
            llvm::FunctionType::get(i32, {native_ptr, native_ptr, i64,
                native_pointer_type(context, loan_ptr), native_pointer_type(context, loan_ptr)}, false));
        arrayAdd = module.getOrInsertFunction("oreslang_int_array_try_add",
            llvm::FunctionType::get(i32, {native_ptr, i64, i64}, false));
        // Each opaque handle slot is i64. Arrays of handle-slot pointers
        // require an extra pointer layer in LLVM typed-pointer toolchains.
        arrayPrepareFilledMany = module.getOrInsertFunction(
            "oreslang_int_array_try_prepare_filled_many",
            llvm::FunctionType::get(i32,
                {native_ptr, i64, loan_ptr, loan_ptr, loan_ptr}, false));
        arrayCommitMany = module.getOrInsertFunction(
            "oreslang_int_array_commit_many",
            llvm::FunctionType::get(voidTy,
                {native_ptr, i64, native_pointer_type(context, loan_ptr),
                 native_pointer_type(context, loan_ptr)}, false));
        arrayAbort = module.getOrInsertFunction(
            bounded_allocator_provider
                ? "oreslang_freestanding_panic"
                : "abort",
            llvm::FunctionType::get(voidTy, {}, false));
        arrayUnhandled = module.getOrInsertFunction(
            "oreslang_int_array_unhandled_resource_failure",
            llvm::FunctionType::get(voidTy, {i32}, false));
        arrayGet = module.getOrInsertFunction("oreslang_int_array_get",
            llvm::FunctionType::get(i64, {native_ptr, i64, i64}, false));
        arraySet = module.getOrInsertFunction("oreslang_int_array_set",
            llvm::FunctionType::get(voidTy, {native_ptr, i64, i64, i64}, false));
        arrayClear = module.getOrInsertFunction("oreslang_int_array_clear",
            llvm::FunctionType::get(voidTy, {native_ptr, i64}, false));
        arrayReserve = module.getOrInsertFunction("oreslang_int_array_try_reserve",
            llvm::FunctionType::get(i32, {native_ptr, i64, i64}, false));
        arrayLength = module.getOrInsertFunction("oreslang_int_array_length",
            llvm::FunctionType::get(i64, {native_ptr, i64}, false));
        arrayDrop = module.getOrInsertFunction("oreslang_int_array_drop",
            llvm::FunctionType::get(voidTy, {native_ptr, i64}, false));
        arrayClose = module.getOrInsertFunction("oreslang_int_array_region_close",
            llvm::FunctionType::get(voidTy, {native_ptr}, false));
    }
    auto open_array_region = [&](llvm::IRBuilder<>& insertion, llvm::Value* out, const std::string& name) {
        if (nested_collection_region)
            return insertion.CreateCall(arrayOpenWithLimit, {llvm::ConstantInt::get(i64, 1024), out}, name);
        return insertion.CreateCall(arrayOpen, {out}, name);
    };


    // Only generated source actors resolve this native scheduler/heap ABI.
    // No actor imports appear in ordinary scalar/class compilation.
    llvm::FunctionCallee fieldInit, fieldRead, fieldWrite;
    // All compiler-generated source actor references are non-address
    // 64-bit incarnation IDs, including root CONTROL await callbacks.
    const bool source_graceful_stop = std::any_of(source.functions.begin(), source.functions.end(), [](const Function& fn) {
        return std::any_of(fn.actor_actions.begin(), fn.actor_actions.end(), [](const ActorAction& action) {
            return action.kind == ActorAction::Kind::GracefulStop;
        });
    });
    if (source_graceful_stop && (wasm32_target || cortex_m_target || tenant_vm_guest))
        throw std::runtime_error("native graceful_stop requires hosted native root join");
    llvm::FunctionCallee sourceSpawn, sourceSpawnTask, sourceSpawnPlannedTask, sourceSend, sourceStop, sourceGracefulStop, sourceRequestStop,
        sourceAwaitReady, sourceAwaitDone, sourceWaitReadyBlocking;
    llvm::FunctionCallee actorScopedNew, actorScopedDrop;
    llvm::FunctionCallee actorFramePush, actorFrameStore, actorFrameLoad, actorFramePop;
    llvm::FunctionCallee actorFrameStoreString, actorFrameLoadString;
    std::unordered_map<std::string, llvm::Function*> actorInits, actorHandlers, actorTaskResumes;
    std::unordered_map<std::string, llvm::GlobalVariable*> actorTaskPlans;
    for (const auto& actor : source.actors)
        if (actor.explicit_frame_budget && (wasm32_target || cortex_m_target || tenant_vm_guest))
            throw std::runtime_error("actor frame budgets require hosted native handlers");
    if (!source.actors.empty() && wasm32_target && tenant_vm_guest) {
        // References are i64 here, and name actors only within the caller's own VM. Each import is
        // checked against exactly this signature when the guest is admitted.
        auto* voidTy = llvm::Type::getVoidTy(context);
        sourceSpawn = module.getOrInsertFunction("oreslang_vm_spawn", llvm::FunctionType::get(i64, {i64}, false));
        sourceSend = module.getOrInsertFunction("oreslang_vm_send", llvm::FunctionType::get(voidTy, {i64, i64}, false));
        sourceStop = module.getOrInsertFunction("oreslang_vm_stop", llvm::FunctionType::get(voidTy, {i64}, false));
    }
    if (!source.actors.empty() && !wasm32_target) {
        auto* voidTy = llvm::Type::getVoidTy(context);
        fieldInit = module.getOrInsertFunction("ores_actor_i64_heap_field_try_init",
            llvm::FunctionType::get(i32, {native_ptr, i64, i64, i64, i64, i32}, false));
        fieldRead = module.getOrInsertFunction("ores_actor_i64_heap_field_try_read",
            llvm::FunctionType::get(i32, {native_ptr, i64, i64, i64, native_ptr}, false));
        fieldWrite = module.getOrInsertFunction("ores_actor_i64_heap_field_try_write",
            llvm::FunctionType::get(i32, {native_ptr, i64, i64, i64, i64}, false));
        actorScopedNew = module.getOrInsertFunction("ores_actor_i64_heap_scoped_try_new",
            llvm::FunctionType::get(i32,
                {native_ptr, i64, i64, i64, native_ptr}, false));
        actorScopedDrop = module.getOrInsertFunction("ores_actor_i64_heap_scoped_drop",
            llvm::FunctionType::get(voidTy,
                {native_ptr, i64, i64, native_ptr}, false));
        // First preallocated actor-owned logical frame ABI: source receiver
        // scalar message crosses the frame, not just a carrier C alloca.
        // The SourceActorBootstrap binding authenticates the physical turn.
        // These calls are statically linked; no runtime compiler/JIT is used.
        actorFramePush = module.getOrInsertFunction("oreslang_source_actor_frame_push",
            llvm::FunctionType::get(i32, {}, false));
        actorFrameStore = module.getOrInsertFunction("oreslang_source_actor_frame_store_i64",
            llvm::FunctionType::get(i32, {i64}, false));
        actorFrameLoad = module.getOrInsertFunction("oreslang_source_actor_frame_load_i64",
            llvm::FunctionType::get(i32, {native_ptr}, false));
        if (std::any_of(source.actors.begin(), source.actors.end(),
                [](const ActorDecl& actor) { return actor.ingress == ActorIngress::MailString; })) {
            actorFrameStoreString = module.getOrInsertFunction("oreslang_source_actor_frame_store_string",
                llvm::FunctionType::get(i32, {i64}, false));
            actorFrameLoadString = module.getOrInsertFunction("oreslang_source_actor_frame_load_string",
                llvm::FunctionType::get(i32, {native_ptr}, false));
        }
        actorFramePop = module.getOrInsertFunction("oreslang_source_actor_frame_pop",
            llvm::FunctionType::get(i32, {}, false));
        sourceSpawn = module.getOrInsertFunction("oreslang_source_actor_spawn_id",
            llvm::FunctionType::get(i64, {native_ptr, native_ptr, i64}, false));
        sourceSend = module.getOrInsertFunction("oreslang_source_actor_send_id",
            llvm::FunctionType::get(voidTy, {i64, i64}, false));
        sourceStop = module.getOrInsertFunction("oreslang_source_actor_stop_id",
            llvm::FunctionType::get(voidTy, {i64}, false));
        if (source_graceful_stop) {
            sourceGracefulStop = module.getOrInsertFunction("oreslang_source_actor_graceful_stop_id",
                llvm::FunctionType::get(voidTy, {i64}, false));
        }
        if (std::any_of(source.functions.begin(), source.functions.end(),
                [](const Function& f) { return bool(f.bounded_actor_churn); }))
            sourceWaitReadyBlocking = module.getOrInsertFunction(
                "oreslang_source_actor_wait_ready_blocking_id",
                llvm::FunctionType::get(i32, {i64}, false));
        sourceRequestStop = module.getOrInsertFunction(
            "oreslang_source_actor_request_stop_id",
            llvm::FunctionType::get(voidTy, {i64}, false));
        sourceAwaitReady = module.getOrInsertFunction(
            "oreslang_source_actor_await_ready_id",
            llvm::FunctionType::get(i64, {i64, native_ptr, i64}, false));
        sourceAwaitDone = module.getOrInsertFunction(
            "oreslang_source_actor_await_done_id",
            llvm::FunctionType::get(i64, {i64, native_ptr, i64}, false));
        for (const auto& actor : source.actors) {
            const std::string prefix = "oreslang_actor_" + actor.name + "_";
            auto* actorInit = llvm::Function::Create(
                llvm::FunctionType::get(voidTy, {native_ptr, i64, i64}, false),
                llvm::Function::ExternalLinkage, prefix + "init", module);
            // Preserve the target's unwind attributes while selecting exactly
            // one handler ABI (ordinary or task-backed).
            if (cortex_m_target) actorInit->addFnAttr(llvm::Attribute::NoUnwind);
            actorInits.emplace(actor.name, actorInit);
            if (actor.http_response) {
                // The transport admits a fresh actor for terminal self.end.
                // The source action itself is committed only on the response WAKE.
                auto* terminal = llvm::Function::Create(llvm::FunctionType::get(i32, {}, false),
                    llvm::Function::ExternalLinkage, prefix + "http_terminal", module);
                llvm::IRBuilder<> metadata(llvm::BasicBlock::Create(context, "entry", terminal));
                metadata.CreateRet(metadata.getInt32(actor.http_response->end_after_response ? 1 : 0));
                auto* receive_mode = llvm::Function::Create(llvm::FunctionType::get(i32, {}, false),
                    llvm::Function::ExternalLinkage, prefix + "http_receive_mode", module);
                llvm::IRBuilder<> mode_metadata(llvm::BasicBlock::Create(context, "entry", receive_mode));
                mode_metadata.CreateRet(mode_metadata.getInt32(actor.serial_receive ? 1 : 0));
                auto* unary = llvm::Function::Create(llvm::FunctionType::get(i32, {}, false),
                    llvm::Function::ExternalLinkage, prefix + "http_unary", module);
                llvm::IRBuilder<> unary_metadata(llvm::BasicBlock::Create(context, "entry", unary));
                unary_metadata.CreateRet(unary_metadata.getInt32(actor.unary_http ? 1 : 0));
                auto* execution_domain = llvm::Function::Create(llvm::FunctionType::get(i32, {}, false),
                    llvm::Function::ExternalLinkage, prefix + "http_execution_domain", module);
                llvm::IRBuilder<> domain_metadata(llvm::BasicBlock::Create(context, "entry", execution_domain));
                domain_metadata.CreateRet(domain_metadata.getInt32(
                    actor.execution_domain == ActorExecutionDomain::Isolated ? 1 : 0));
                auto* heap_slots = llvm::Function::Create(llvm::FunctionType::get(i64, {}, false),
                    llvm::Function::ExternalLinkage, prefix + "http_heap_slots", module);
                llvm::IRBuilder<> layout(llvm::BasicBlock::Create(context, "entry", heap_slots));
                layout.CreateRet(layout.getInt64(actor.fields.size() + actor.on_message.locals.size()));
            }
            if (actor.hosted_socket_deadline_ns) {
                auto* resume_type = llvm::FunctionType::get(i64, {i64}, false);
                auto* resume = llvm::Function::Create(resume_type,
                    llvm::Function::InternalLinkage, prefix + "read_resume", module);
                llvm::IRBuilder<> complete(llvm::BasicBlock::Create(context, "entry", resume));
                if (actor.hosted_socket_result_binding.empty()) {
                    complete.CreateRet(resume->getArg(0));
                } else {
                    auto* slot = complete.CreateAlloca(i64, nullptr, "read.result.slot");
                    complete.CreateStore(resume->getArg(0), slot);
                    const std::unordered_map<std::string, llvm::Value*> values{
                        {actor.hosted_socket_result_binding, slot}};
                    const std::unordered_map<std::string, llvm::Value*> noFields;
                    const std::unordered_map<std::string, llvm::Function*> noFunctions;
                    RegionMoveLowering checked;
                    checked.checked_failure =
                        llvm::BasicBlock::Create(context, "read.arithmetic.failure", resume);
                    auto* result = lower(*actor.on_message.result, complete, i64,
                        values, noFields, noFunctions, &checked);
                    complete.CreateRet(result);
                    complete.SetInsertPoint(checked.checked_failure);
                    auto panic = module.getOrInsertFunction("oreslang_source_actor_panic",
                        llvm::FunctionType::get(voidTy, {}, false));
                    complete.CreateCall(panic);
                    complete.CreateRet(llvm::ConstantInt::get(i64, 0));
                }

                auto spawn_host_read = module.getOrInsertFunction(
                    "oreslang_source_actor_spawn_host_read_id",
                    llvm::FunctionType::get(i64, {native_ptr, native_ptr, i64, i32, i64}, false));
                auto* host_entry = llvm::Function::Create(
                    llvm::FunctionType::get(i64, {i32}, false),
                    llvm::Function::ExternalLinkage, prefix + "spawn_host_read", module);
                llvm::IRBuilder<> bind(llvm::BasicBlock::Create(context, "entry", host_entry));
                bind.CreateRet(bind.CreateCall(spawn_host_read, {
                    bind.CreatePointerCast(actorInits.at(actor.name), native_ptr),
                    bind.CreatePointerCast(resume, native_ptr),
                    llvm::ConstantInt::get(i64, actor.fields.size()), host_entry->getArg(0),
                    llvm::ConstantInt::get(i64, *actor.hosted_socket_deadline_ns)}));
            } else if (actor.on_message.actor_task_await_name.empty()) {
                const char* suffix = "on_message";
                if (actor.ingress == ActorIngress::MailString) suffix = "receive_string";
                auto* actorHandler = llvm::Function::Create(
                    llvm::FunctionType::get(i64, {native_ptr, i64, i64, i64}, false),
                    llvm::Function::ExternalLinkage, prefix + suffix, module);
                if (cortex_m_target) actorHandler->addFnAttr(llvm::Attribute::NoUnwind);
                actorHandlers.emplace(actor.name, actorHandler);
            } else {
                sourceSpawnTask = module.getOrInsertFunction("oreslang_source_actor_spawn_task_id",
                    llvm::FunctionType::get(i64, {native_ptr, native_ptr, native_ptr, i64}, false));
                const auto& steps = actor.on_message.source_tasks.front().steps;
                if (!steps.empty()) {
                    sourceSpawnPlannedTask = module.getOrInsertFunction(
                        "oreslang_source_actor_spawn_planned_task_id",
                        llvm::FunctionType::get(i64,
                            {native_ptr, native_ptr, native_ptr, i64, native_ptr, i64}, false));
                    auto* entry = llvm::StructType::get(context, {i64, i64});
                    std::vector<llvm::Constant*> entries;
                    for (const auto& step : steps) {
                        const auto kind = step.kind == SourceTaskI64Binding::Step::Kind::Sleep
                            ? ORES_SOURCE_ACTOR_TASK_SLEEP : ORES_SOURCE_ACTOR_TASK_COOPERATE;
                        entries.push_back(llvm::ConstantStruct::get(entry, {
                            llvm::ConstantInt::get(i64, kind),
                            llvm::ConstantInt::get(i64, step.delay_ns)}));
                    }
                    auto* plan_type = llvm::ArrayType::get(entry, entries.size());
                    auto* plan = new llvm::GlobalVariable(module, plan_type, true,
                        llvm::GlobalValue::PrivateLinkage, llvm::ConstantArray::get(plan_type, entries),
                        prefix + "task_steps");
                    actorTaskPlans.emplace(actor.name, plan);
                }
                actorHandlers.emplace(actor.name, llvm::Function::Create(
                    llvm::FunctionType::get(i32, {native_ptr}, false),
                    llvm::Function::ExternalLinkage, prefix + "task_body", module));
                actorTaskResumes.emplace(actor.name, llvm::Function::Create(
                    llvm::FunctionType::get(i64, {i64}, false),
                    llvm::Function::ExternalLinkage, prefix + "task_resume", module));
            }
        }
    }
    std::unordered_map<std::string, llvm::Function*> declarations;
    std::unordered_map<std::string, llvm::StructType*> class_types;
    std::unordered_map<std::string, const ClassDecl*> record_classes;
    std::unordered_map<std::string, std::uint64_t> record_schemas;
    llvm::FunctionCallee record_new, record_get, record_check, sum_check;
    if (record_runtime) {
        record_new = module.getOrInsertFunction("ores_record_new",
            llvm::FunctionType::get(i64, {i64, i64, native_ptr}, false));
        record_get = module.getOrInsertFunction("ores_record_get",
            llvm::FunctionType::get(i64, {i64, i64, i64}, false));
        sum_check = module.getOrInsertFunction("ores_record_check_shape",
            llvm::FunctionType::get(i64, {i64, i64, i64}, false));
        record_check = module.getOrInsertFunction("ores_record_check",
            llvm::FunctionType::get(i64, {i64, i64}, false));
    }
    std::unordered_map<std::string, std::unordered_map<std::string, std::size_t>> field_indices;
    std::unordered_map<std::string, bool> class_has_arrays;
    std::unordered_map<std::string, std::vector<std::size_t>> class_array_parameters;
    std::unordered_map<std::string, bool> owning_results;
    for (const auto& source_class : source.classes) {
        const auto& cls = flat_classes.at(source_class.name);
        record_classes.emplace(cls.name, &cls);
        record_schemas.emplace(cls.name, record_schemas.size() + 1);
        class_has_arrays.emplace(cls.name, layouts.at(cls.name).owns_arrays);
        std::vector<llvm::Type*> layout(cls.fields.size(), i64);
        class_types.emplace(cls.name, llvm::StructType::create(context, layout, cls.name));
        std::unordered_map<std::string, std::size_t> indices;
        for (std::size_t i = 0; i < cls.fields.size(); ++i)
            indices.emplace(cls.fields[i].name, i);
        field_indices.emplace(cls.name, std::move(indices));
    }

    for (const auto& type : source.sum_types) record_schemas.emplace(type.name, record_schemas.size() + 1);
    native_record_rounds_v1::Facts record_facts;
    for (const auto& [name, cls] : flat_classes)
        for (std::size_t i = 0; i < cls.fields.size(); ++i)
            if (!cls.fields[i].sum_type.empty()) record_facts.handle_fields.emplace(record_schemas.at(name), i);
    for (const auto& type : source.sum_types)
        if (!type.value_class.empty()) record_facts.handle_fields.emplace(record_schemas.at(type.name), 1);

    // Exact by-value i64 / borrowed-i64-pointer argument types for all
    // same-module functions; no unsound conversion to i64 is permitted.
    // Unique free functions retain their ABI symbol, overloaded families use arity slots.
    std::unordered_map<std::string, std::size_t> family_sizes;
    for (const auto& fn : source.functions) ++family_sizes[fn.name];
    // The existing typed native frontend admits concrete int generic
    // arguments only. Freeze a canonical, bounded one-per-declaration
    // specialization map before emitting any function bodies.
    const auto frozen_i64_dispatch = freeze_native_i64_dispatch_image(source);
    // The frozen image carries exact compiler-owned selectors, concrete type
    // tuples, bounded closure evidence and symbol suffixes. Do not replace
    // it with JIT profile data or a runtime name registry.
    std::unordered_set<std::string> emitted_function_symbols;
    std::unordered_map<std::string, llvm::Function*> frozen_scalar_callees;
    std::unordered_map<std::string, std::string> frozen_scalar_symbols;
    std::size_t emitted_concrete_specializations = 0;
    for (const auto& fn : source.functions) {
        const auto* specialization = frozen_i64_dispatch.find_direct(
            native_function_slot(fn.name, fn.parameters.size()));
        // Single compiler-owned symbol planner covers qualified module names,
        // overload slots, concrete generic ABI suffixes and reserved runtime
        // names. Do this before LLVM is allowed to silently uniquify a global.
        const std::string symbol = plan_native_aot_function_symbol(
            source, fn, frozen_i64_dispatch, family_sizes.at(fn.name),
            native_main, cortex_m_target);
        if (!emitted_function_symbols.insert(symbol).second)
            throw std::runtime_error("native AOT emitted function symbol collision");
        if (module.getNamedValue(symbol))
            throw std::runtime_error("native AOT direct dispatch linker symbol collision");
        std::vector<llvm::Type*> argument_types;
        for (const auto& param : fn.parameters)
            argument_types.push_back(param.class_name.empty()
                ? (param.mode == Parameter::Mode::Value ? i64 : loan_ptr)
                : native_pointer_type(context, class_types.at(param.class_name)));
        std::vector<std::size_t> hidden;
        for (std::size_t i = 0; i < fn.parameters.size(); ++i)
            if (fn.parameters[i].int_array ||
                    (!fn.parameters[i].class_name.empty() && class_has_arrays.at(fn.parameters[i].class_name))) {
                hidden.push_back(i);
                argument_types.push_back(native_ptr);
            }
        class_array_parameters.emplace(native_function_slot(fn.name, fn.parameters.size()), hidden);
        const bool owning = class_owns_result(fn.return_class);
        owning_results.emplace(native_function_slot(fn.name, fn.parameters.size()), owning);
        if (owning) { argument_types.push_back(native_ptr); argument_types.push_back(native_ptr); }
        llvm::FunctionType* signature = llvm::FunctionType::get(
            fn.returns_void ? llvm::Type::getVoidTy(context) : i64,
            argument_types, false);
        if (specialization != nullptr) {
            // Compare the LLVM physical ABI to the independently frozen
            // typed parameter modes before binding the direct-call symbol.
            // Hidden collection-region pointers and owned-return slots are
            // compiler-generated ABI parameters. Demand the *exact* count:
            // matching only explicit source arguments would silently allow
            // a dropped or forged trailing ownership parameter.
            std::size_t frozen_hidden_regions = 0;
            for (const auto& param : specialization->parameter_abi)
                if (!param.class_name.empty() && class_has_arrays.at(param.class_name))
                    ++frozen_hidden_regions;
            const std::size_t frozen_result_slots =
                class_owns_result(specialization->return_class) ? 2 : 0;
            if (hidden.size() != frozen_hidden_regions ||
                (owning ? 2u : 0u) != frozen_result_slots ||
                signature->getNumParams() !=
                    specialization->parameter_abi.size() +
                    frozen_hidden_regions + frozen_result_slots ||
                signature->getReturnType()->isVoidTy() != specialization->returns_void ||
                (!specialization->returns_void &&
                 signature->getReturnType() != i64))
                throw std::runtime_error("native AOT specialized LLVM function ABI mismatch");
            for (std::size_t i = 0; i < specialization->parameter_abi.size(); ++i) {
                const auto& param = specialization->parameter_abi[i];
                llvm::Type* expected = param.class_name.empty()
                    ? (param.mode == Parameter::Mode::Value ? i64 : loan_ptr)
                    : native_pointer_type(context, class_types.at(param.class_name));
                if (signature->getParamType(i) != expected)
                    throw std::runtime_error("native AOT specialized LLVM parameter ABI mismatch");
            }
        }
        // A public function named read, close or poll would replace the C
        // library's for the runtime that is linked into the same program.
        const bool named_like_c_library = native_main && is_c_library_name(symbol);
        llvm::Function* declaration = llvm::Function::Create(
            signature,
            (bounded_scalar_recursion || named_like_c_library ||
             fn.native_internal || fn.async_source_i64 ||
             !fn.c_export_u32_symbol.empty() ||
             specialization != nullptr)
                ? llvm::Function::InternalLinkage
                : llvm::Function::ExternalLinkage,
            symbol, module);
        if (cortex_m_target)
            declaration->addFnAttr(llvm::Attribute::NoUnwind);
        // LLVM may silently uniquify a symbol after a collision with a
        // runtime/import declaration. That would sever the frozen dispatch
        // target even when our source-function symbol set is collision-free.
        if (declaration->getName().str() != symbol)
            throw std::runtime_error("native AOT direct dispatch linker symbol collision");
        // Compiler-emitted metadata for the exact native callable. Native IR
        // metadata is NOT a runtime probe and may not survive object emission:
        // the authenticated artifact sidecar remains a separate future gate.
        if (auto id = routine_source_ids.find(
                native_function_slot(fn.name, fn.parameters.size()));
                id != routine_source_ids.end()) {
            declaration->setMetadata(
                "atto.source.routine_id.v1",
                llvm::MDNode::get(context, {llvm::MDString::get(context, id->second)}));
        }
        if (specialization != nullptr) {
            const auto selector = native_function_slot(fn.name, fn.parameters.size());
            if (!frozen_scalar_callees.emplace(selector, declaration).second ||
                !frozen_scalar_symbols.emplace(selector, symbol).second)
                throw std::runtime_error("duplicate native AOT frozen callee ledger identity");
            ++emitted_concrete_specializations;
        }
        // Forward references must already expose parameter labels.
        std::size_t label_index = 0;
        for (auto& formal : declaration->args()) {
            if (label_index < fn.parameters.size()) formal.setName(fn.parameters[label_index].name);
            else if (label_index < fn.parameters.size() + hidden.size())
                formal.setName("$region." + fn.parameters[hidden.at(label_index - fn.parameters.size())].name);
            else formal.setName(label_index == fn.parameters.size() + hidden.size() ? "$result" : "$result.region");
            ++label_index;
        }
        if (!declarations.emplace(native_function_slot(fn.name, fn.parameters.size()),
                                  declaration).second)
            throw std::runtime_error("native AOT duplicate declaration selector");
    }
    if (emitted_concrete_specializations != frozen_i64_dispatch.direct_targets.size())
        throw std::runtime_error("native AOT frozen direct dispatch image incomplete at emission");
    for (const auto& fn : source.functions) {
        // Authenticated at the semantic admission layer: the exact, declared
        // C ABI symbol stays an external declaration. It must be satisfied
        // by the already-approved statically linked object, never by source
        // code, an inferred symbol alias, or a generated empty function body.
        if (fn.foreign_import || interface_declarations.count(fn.name)) continue;
        llvm::Function* function = declarations.at(native_function_slot(fn.name, fn.parameters.size()));
        llvm::BasicBlock* admission = bounded_scalar_recursion
            ? llvm::BasicBlock::Create(context, "atto.frame.admission", function)
            : nullptr;
        llvm::BasicBlock* entry = llvm::BasicBlock::Create(context, "entry", function);
        llvm::BasicBlock* frame_failed = bounded_scalar_recursion
            ? llvm::BasicBlock::Create(context, "atto.frame.failed.return", function)
            : nullptr;
        if (bounded_scalar_recursion) {
            llvm::IRBuilder<> guard(admission);
            llvm::Value* depth = guard.CreateLoad(i64, guest_frame_depth,
                "atto.frame.depth.before");
            llvm::BasicBlock* denied = llvm::BasicBlock::Create(
                context, "atto.frame.denied", function);
            llvm::BasicBlock* admitted = llvm::BasicBlock::Create(
                context, "atto.frame.admitted", function);
            guard.CreateCondBr(guard.CreateICmpUGE(depth,
                llvm::ConstantInt::get(i64, 64)), denied, admitted);
            guard.SetInsertPoint(denied);
            guard.CreateStore(guard.getTrue(), guest_frame_exhausted);
            // This call was not admitted: do not decrement the previous depth.
            guard.CreateRet(llvm::ConstantInt::get(i64, 0));
            guard.SetInsertPoint(admitted);
            guard.CreateStore(guard.CreateAdd(depth,
                llvm::ConstantInt::get(i64, 1)), guest_frame_depth);
            guard.CreateBr(entry);
        }
        llvm::IRBuilder<> builder(entry);
        std::unordered_map<std::string, llvm::Value*> storage;
        std::unordered_map<std::string, llvm::Value*> field_storage;
        std::unordered_map<std::string, llvm::Value*> class_array_regions;
        auto register_subobjects = [&](const std::string& owner, const std::string& type, llvm::Value* slot) {
            std::vector<std::string> names;
            for (const auto& child : layouts.at(type).subobjects) {
                const auto key = field_key(owner, child.first);
                auto* address = builder.CreateStructGEP(class_types.at(type), slot, static_cast<unsigned>(layouts.at(type).offsets.at(child.first)));
                auto* typed = builder.CreateBitCast(address, native_pointer_type(context, class_types.at(child.second)));
                if (!storage.emplace(key, typed).second) throw std::runtime_error("nested native storage collision");
                if (class_array_regions.count(owner)) class_array_regions.emplace(key, class_array_regions.at(owner));
                names.push_back(key);
            }
            return names;
        };

        const auto& hidden = class_array_parameters.at(native_function_slot(fn.name, fn.parameters.size()));
        const bool owning_return = owning_results.at(native_function_slot(fn.name, fn.parameters.size()));
        const bool status_return = status_results.count(native_function_slot(fn.name, fn.parameters.size())) != 0;
        llvm::Value* result_destination = owning_return ? function->getArg(fn.parameters.size() + hidden.size()) : nullptr;
        llvm::Value* result_region = owning_return ? function->getArg(fn.parameters.size() + hidden.size() + 1) : nullptr;
        for (std::size_t i = 0; i < hidden.size(); ++i)
            class_array_regions.emplace(fn.parameters[hidden[i]].name, function->getArg(fn.parameters.size() + i));
        std::size_t index = 0;
        for (auto& arg : function->args()) {
            if (index == fn.parameters.size()) break;
            const Parameter& param = fn.parameters[index++];
            arg.setName(param.name);
            if (!param.sum_type.empty())
                (param.mode == Parameter::Mode::Value ? record_facts.handles : record_facts.handle_pointers).insert(&arg);
            if (!param.class_name.empty()) {
                storage.emplace(param.name, &arg);
                for (const auto& [field, field_index] : field_indices.at(param.class_name)) {
                    field_storage.emplace(field_key(param.name, field),
                        builder.CreateStructGEP(class_types.at(param.class_name), &arg,
                            static_cast<unsigned>(field_index), param.name + "." + field));
                }
                register_subobjects(param.name, param.class_name, &arg);
            } else if (param.mode == Parameter::Mode::Value) {
                llvm::Value* slot = builder.CreateAlloca(i64, nullptr, param.name + ".slot");
                llvm::Value* incoming = &arg;
                if (param.scalar_type == ScalarType::Bool) {
                    // Public/native callers are not trusted to preserve the
                    // source-level canonical bool representation. Normalize
                    // every nonzero ABI value to exactly 1 at function entry.
                    incoming = builder.CreateZExt(
                        builder.CreateICmpNE(&arg, llvm::ConstantInt::get(i64, 0),
                            param.name + ".bool.abi.i1"),
                        i64, param.name + ".bool.abi");
                }
                builder.CreateStore(incoming, slot);
                storage.emplace(param.name, slot);
            } else {
                storage.emplace(param.name, &arg);
            }
        }

        const auto cover = [&](std::uint32_t site) { probes.count(builder, site); };
        cover(fn.coverage_entry);

        for (const auto& parameter : fn.parameters) if (!parameter.sum_type.empty()) {
            auto* handle = builder.CreateLoad(i64, storage.at(parameter.name));
            checked_sum_tag(builder, i64, handle, record_schemas.at(parameter.sum_type), native_sum(source, parameter.sum_type).kind == NativeSumType::Kind::Option ? 2 : 3, sum_check, record_get);
        }

        // A compiler-minted actor incarnation ID, never an integer value
        // converted from a host address. Linear ActorRef cannot escape into
        // source scalar values, native calls, or foreign FFI.
        std::unordered_map<std::string, llvm::Value*> actorRefs;
        auto emit_actor_spawn = [&](const ActorSpawnBinding& spawn) {
            if (tenant_vm_guest && spawn.after_actor_effect)
                throw std::runtime_error("late actor spawn requires physical host stop semantics");
            if (tenant_vm_guest) {
                const auto kind = std::find_if(source.actors.begin(), source.actors.end(),
                    [&](const ActorDecl& a) { return a.name == spawn.actor_type; }) - source.actors.begin();
                actorRefs.emplace(spawn.name, builder.CreateCall(sourceSpawn,
                    {llvm::ConstantInt::get(i64, static_cast<std::uint64_t>(kind))}, spawn.name + ".actor.ref"));
                return;
            }
            llvm::Value* ctor = builder.CreatePointerCast(actorInits.at(spawn.actor_type),
                native_ptr);
            llvm::Value* handler = builder.CreatePointerCast(actorHandlers.at(spawn.actor_type),
                native_ptr);
            const auto actor = std::find_if(source.actors.begin(), source.actors.end(),
                [&](const ActorDecl& a) { return a.name == spawn.actor_type; });
            auto* fields = llvm::ConstantInt::get(i64,
                atto::actor_image_v1::slot_capacity(*actor));
            const auto continuation = actorTaskResumes.find(spawn.actor_type);
            llvm::Value* ref;
            const auto name = spawn.name + ".actor.checked.id";
            if (continuation == actorTaskResumes.end()) {
                ref = builder.CreateCall(sourceSpawn, {ctor, handler, fields}, name);
            } else {
                auto* resume = builder.CreatePointerCast(continuation->second, native_ptr);
                const auto plan = actorTaskPlans.find(spawn.actor_type);
                if (plan == actorTaskPlans.end())
                    ref = builder.CreateCall(sourceSpawnTask, {ctor, handler, resume, fields}, name);
                else
                    ref = builder.CreateCall(sourceSpawnPlannedTask, {ctor, handler, resume, fields,
                        builder.CreatePointerCast(plan->second, native_ptr),
                        llvm::ConstantInt::get(i64, actor->on_message.source_tasks.front().steps.size())}, name);
            }
            actorRefs.emplace(spawn.name, ref);
        };
        for (const auto& spawn : fn.actor_spawns)
            if (!spawn.after_actor_effect) emit_actor_spawn(spawn);
        // An explicitly "owned int" lives in a bounded native C region;
        // ordinary int remains stack-owned. Both allow only call-scoped loans.
        struct LocalSlot {
            std::string name;
            llvm::Value* address;
            bool heap_owned;
            std::uint64_t bytes;
            bool int_array = false;
            std::vector<std::string> owned_array_fields;
            bool actor_region_object = false;
            const NativeSumType* nominal_sum = nullptr;
            llvm::Value* projection_token = nullptr;
            const ClassDecl* projection_class = nullptr;
            bool mutable_projection = false;
        };
        std::vector<LocalSlot> lexical_slots;
        std::unordered_map<std::string, llvm::Value*> owned_live_flags;
        const auto heap_count = std::count_if(fn.locals.begin(), fn.locals.end(),
            [](const LocalBinding& b) { return b.heap_owned; });
        llvm::Value* region = nullptr;
        if (heap_count != 0)
            region = builder.CreateCall(regionOpen,
                {llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(i64),
                                        static_cast<std::uint64_t>(heap_count))}, "native.owned.region");
        std::unordered_set<std::string> array_names;
        for (const auto& param : fn.parameters) if (param.int_array) array_names.insert(param.name);
        std::unordered_set<std::string> array_field_keys;
        for (const auto& param : fn.parameters) if (!param.class_name.empty())
            for (const auto& field : record_classes.at(param.class_name)->fields)
                if (field.int_array) array_field_keys.insert(field_key(param.name, field.name));
        std::size_t array_owner_count = 0;
        std::function<void(const Statement&)> count_scoped_arrays = [&](const Statement& stmt) {
            if (stmt.kind == Statement::Kind::ScopedLocal && stmt.branch_local->int_array)
                ++array_owner_count;
            if (stmt.kind == Statement::Kind::ScopedLocal && !stmt.branch_local->projected_array_loan &&
                    (stmt.branch_local->explicit_factory_take ||
                     (stmt.branch_local->record_view && class_owns_arrays(stmt.branch_local->class_name))))
                for (const auto& fld : record_classes.at(stmt.branch_local->class_name)->fields)
                    if (fld.int_array) ++array_owner_count;
            for (const auto& child : stmt.then_statements) count_scoped_arrays(child);
            for (const auto& child : stmt.else_statements) count_scoped_arrays(child);
        };
        for (const auto& stmt : fn.statements) count_scoped_arrays(stmt);
        for (const auto& local : fn.locals) {
            if (local.int_array) {
                array_names.insert(local.name);
                ++array_owner_count;
            } else if (local.new_class || (local.record_view && !local.projected_array_loan && class_owns_arrays(local.class_name))) {
                const auto* cls = &flat_classes.at(local.class_name);
                for (const auto& fld : cls->fields)
                        if (fld.int_array) ++array_owner_count;
            }
        }
        // A compiler-owned four-array transaction stages four further
        // handles that must each have an initialized cleanup shadow before
        // the runtime can allocate. Whole-class moves add no new handles.
        for (const auto& statement : fn.statements)
            if (statement.kind == Statement::Kind::ArrayCommitFilled)
                array_owner_count += 4;
        // Every inline array constructor in a possible return path has its
        // own initially-zero cleanup shadow. Only the selected path allocates.
        std::function<void(const Expression*)> count_fresh_arrays = [&](const Expression* expression) {
            if (!expression) return;
            if (expression->kind == Expression::Kind::ArrayConstruct) ++array_owner_count;
            if (expression->kind == Expression::Kind::RecordConstruct)
                for (const auto& field : layouts.source(expression->name).fields)
                    if (field.int_array && !field.constructor_argument) ++array_owner_count;
            if (expression->owned_array_element &&
                    (expression->kind == Expression::Kind::Call || expression->kind == Expression::Kind::SumAccess) &&
                    !expression->resolved_class.empty())
                for (const auto& field : record_classes.at(expression->resolved_class)->fields)
                    if (field.int_array) ++array_owner_count;
            if ((expression->temporary_class_loan || expression->temporary_record_field_read) &&
                    expression->left && !expression->left->resolved_class.empty())
                for (const auto& field : record_classes.at(expression->left->resolved_class)->fields)
                    if (field.int_array) ++array_owner_count;
            if (expression->kind == Expression::Kind::RecordConstruct) {
                const auto& cls = layouts.source(expression->name);
                for (std::size_t i = 0; i < expression->arguments.size(); ++i) {
                    const auto* field = constructor_field(cls, i);
                    const auto& argument = *expression->arguments[i];
                    const auto& child = argument.kind == Expression::Kind::Take ? *argument.left : argument;
                    if (field && !field->class_name.empty() &&
                            (child.kind == Expression::Kind::Call || child.kind == Expression::Kind::SumAccess))
                        for (const auto& leaf : record_classes.at(field->class_name)->fields)
                            if (leaf.int_array) ++array_owner_count;
                }
            }
            count_fresh_arrays(expression->left.get());
            count_fresh_arrays(expression->right.get());
            count_fresh_arrays(expression->when_true.get());
            count_fresh_arrays(expression->when_false.get());
            for (const auto& arg : expression->arguments) count_fresh_arrays(arg.get());
        };
        for (const auto& local : fn.locals) {
            count_fresh_arrays(local.initializer.get());
            for (const auto& argument : local.constructor_arguments) count_fresh_arrays(argument.get());
        }
        count_fresh_arrays(fn.result.get());
        for (const auto& guard : fn.early_returns) {
            count_fresh_arrays(guard.result.get());
            count_fresh_arrays(guard.condition.get());
            count_fresh_arrays(guard.lhs.get());
            count_fresh_arrays(guard.rhs.get());
        }
        std::function<void(const Statement&)> count_return_arrays = [&](const Statement& statement) {
            count_fresh_arrays(statement.expression.get());
            count_fresh_arrays(statement.condition.get());
            count_fresh_arrays(statement.condition_lhs.get());
            count_fresh_arrays(statement.condition_rhs.get());
            count_fresh_arrays(statement.loop_step.get());
            if (statement.branch_local) count_fresh_arrays(statement.branch_local->initializer.get());
            for (const auto& child : statement.then_statements) count_return_arrays(child);
            for (const auto& child : statement.else_statements) count_return_arrays(child);
        };
        for (const auto& statement : fn.statements) count_return_arrays(statement);
        const std::size_t compiled_owner_limit = nested_collection_region ? 1024 : 64;
        if (array_owner_count > compiled_owner_limit)
            throw std::runtime_error("native Array<int> per-function owned handle count exceeds " +
                std::to_string(compiled_owner_limit));
        // Shadow owners are safe at every allocation failure: unlike class
        // field addresses, they are zeroed before the first checked call.
        llvm::Value* array_region = nullptr;
        llvm::Value* array_handle_shadows = nullptr;
        llvm::BasicBlock* array_failure = nullptr;
        llvm::Value* array_failure_status = nullptr;
        std::size_t next_array_shadow = 0;
        std::vector<llvm::Value*> heap_failure_slots;
        std::unordered_map<std::string, llvm::Value*> owned_failure_handles;
        // Maps each currently live source-level owner place to the token
        // shadow assigned at its original allocation. Moving an owner
        // changes the place, never the token or its failure cleanup authority.
        std::unordered_map<std::string, llvm::Value*> array_failure_places;
        if (array_owner_count || !hidden.empty() || (owning_return && class_owns_arrays(fn.return_class))) {
            array_handle_shadows = builder.CreateAlloca(i64,
                llvm::ConstantInt::get(i64, array_owner_count), "array.failure.owners");
            for (std::size_t k = 0; k < array_owner_count; ++k) {
                llvm::Value* address = builder.CreateGEP(i64, array_handle_shadows,
                    llvm::ConstantInt::get(i64, k), "array.failure.slot.init");
                builder.CreateStore(llvm::ConstantInt::get(i64, 0), address);
            }
            for (const auto& local : fn.locals) {
                if (!local.heap_owned) continue;
                llvm::Value* shadow = builder.CreateAlloca(i64, nullptr,
                    local.name + ".owned.failure.slot");
                builder.CreateStore(llvm::ConstantInt::get(i64, 0), shadow);
                heap_failure_slots.push_back(shadow);
                owned_failure_handles.emplace(local.name, shadow);
            }
            array_failure = llvm::BasicBlock::Create(context, "array.resource.failure", function);
            array_failure_status = builder.CreateAlloca(
                llvm::Type::getInt32Ty(context), nullptr, "array.failure.status.slot");
            builder.CreateStore(llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0),
                array_failure_status);
            if (array_owner_count) {
            llvm::Value* open_out = builder.CreateAlloca(native_ptr, nullptr, "array.region.out");
            llvm::Value* open_status = open_array_region(builder, open_out, "array.region.status");
            llvm::BasicBlock* opened = llvm::BasicBlock::Create(
                context, "array.region.open.ok", function);
            llvm::BasicBlock* denied = llvm::BasicBlock::Create(
                context, "array.region.open.failure", function);
            builder.CreateCondBr(builder.CreateICmpEQ(open_status,
                llvm::ConstantInt::get(open_status->getType(), 0)), opened, denied);
            builder.SetInsertPoint(denied);
            // Preserve the actual typed resource status even when open fails
            // before a valid array-region pointer can be published.
            builder.CreateStore(open_status, array_failure_status);
            // A failed open published no native array, but a separate
            // experimental owned-int region may need deterministic cleanup.
            if (region != nullptr) builder.CreateCall(regionClose, {region});
            if (status_return)
                builder.CreateRet(builder.CreateZExt(open_status, i64));
            else {
                builder.CreateCall(arrayUnhandled, {open_status});
                builder.CreateUnreachable();
            }
            builder.SetInsertPoint(opened);
            array_region = builder.CreateLoad(native_ptr, open_out, "native.int.array.region");
            }
        }
        std::unordered_set<std::string> native_box_names;
        for (const auto& binding : fn.locals)
            if (binding.native_box_i64) native_box_names.insert(binding.name);
        std::unordered_map<std::string, ActorRegionFieldLowering> actor_region_fields;
        RegionMoveLowering region_moves{region, regionRead, regionDrop, &owned_live_flags,
            array_region, arrayAdd, arrayGet, arraySet, arrayLength, &array_names,
            &array_field_keys, array_failure, array_failure_status, &owned_failure_handles,
            &record_classes, &record_schemas, record_new, record_get, record_check,
            &class_array_regions, &class_array_parameters, &owning_results};
        region_moves.array_clear = arrayClear;
        region_moves.array_reserve = arrayReserve;
        region_moves.status_results = &status_results;
        region_moves.catch_callees = &source.functions;
        if (replaces_lent_arrays) region_moves.lent_array_shadows = &array_failure_places;
        if (actor_region_v1) {
            region_moves.actor_region_fields = &actor_region_fields;
            region_moves.actor_region_read_i64 = actorRegionGuestRead;
        }
        auto new_checked_array = [&](const std::string& label) -> llvm::Value* {
            if (!array_handle_shadows || next_array_shadow >= array_owner_count)
                throw std::runtime_error("missing native array failure owner slot");
            llvm::IRBuilder<> shadow_slots(llvm::cast<llvm::Instruction>(array_handle_shadows)->getNextNode());
            llvm::Value* address = shadow_slots.CreateGEP(i64, array_handle_shadows,
                llvm::ConstantInt::get(i64, next_array_shadow++),
                label + ".failure.owner");
            array_failure_places.emplace(label, address);
            llvm::Value* status = builder.CreateCall(arrayNew,
                {array_region, address}, label + ".array.create.status");
            llvm::BasicBlock* proceed = llvm::BasicBlock::Create(
                context, label + ".array.created", function);
            llvm::BasicBlock* denied_new = llvm::BasicBlock::Create(
                context, label + ".array.create.failure", function);
            builder.CreateCondBr(builder.CreateICmpEQ(status,
                llvm::ConstantInt::get(status->getType(), 0)),
                proceed, denied_new);
            builder.SetInsertPoint(denied_new);
            builder.CreateStore(status, array_failure_status);
            builder.CreateBr(array_failure);
            builder.SetInsertPoint(proceed);
            return builder.CreateLoad(i64, address, label + ".array.new");
        };
        region_moves.array_drop = arrayDrop;
        region_moves.borrow_array_literal = [&](const Expression& literal) -> llvm::Value* {
            if (literal.kind != Expression::Kind::ArrayConstruct || !literal.native_array_loan || !array_region || !array_failure)
                throw std::runtime_error("Array.of call temporary lacks lexical owner region");
            const auto key = "$array.literal." + std::to_string(next_array_shadow);
            auto* handle = new_checked_array(key);
            auto* shadow = array_failure_places.at(key);
            for (const auto& element : literal.arguments) {
                auto* value = lower(*element, builder, i64, storage, field_storage, declarations, &region_moves);
                auto* status = builder.CreateCall(arrayAdd, {array_region, handle, value}, "array.literal.append.status");
                auto* ok = llvm::BasicBlock::Create(context, "array.literal.appended", function);
                auto* denied = llvm::BasicBlock::Create(context, "array.literal.denied", function);
                builder.CreateCondBr(builder.CreateICmpEQ(status, builder.getInt32(0)), ok, denied);
                builder.SetInsertPoint(denied);
                builder.CreateStore(status, array_failure_status);
                builder.CreateBr(array_failure);
                builder.SetInsertPoint(ok);
            }
            return shadow;
        };
        region_moves.layouts = &layouts;
        region_moves.native_box_names = &native_box_names;
        region_moves.sum_program = &source;
        region_moves.sum_check = sum_check;
        region_moves.hosted_trap_arithmetic = !wasm32_target && !cortex_m_target &&
            !bounded_allocator_provider && !tenant_vm_guest && !actor_region_v1 &&
            source.actors.empty();
        region_moves.frozen_scalar_dispatch = &frozen_i64_dispatch;
        region_moves.frozen_scalar_callees = &frozen_scalar_callees;
        region_moves.frozen_scalar_symbols = &frozen_scalar_symbols;
        using ConstructorValues = std::unordered_map<std::string, llvm::Value*>;
        using ConstructorOwners = std::unordered_map<std::string, std::string>;
        const ConstructorValues no_fields;
        auto owner_place = [&](const std::string& key) {
            return storage.count(key) ? require_native_entry(storage, key, "owning return local storage")
                : require_native_entry(field_storage, key, "owning return projected storage");
        };
        std::function<void(const Expression&, const ClassDecl&, ConstructorValues&, ConstructorOwners&)> collect_constructor;
        collect_constructor = [&](const Expression& construct, const ClassDecl& flattened,
                                    ConstructorValues& values, ConstructorOwners& owners) {
            for (std::size_t i = 0; i < construct.arguments.size(); ++i) {
                const auto* original = constructor_field(layouts.source(flattened.name), i);
                const auto& argument = *construct.arguments[i];
                const auto& child = argument.kind == Expression::Kind::Take ? *argument.left : argument;
                if (original && !original->class_name.empty()) {
                    const auto& nested = *record_classes.at(original->class_name);
                    ConstructorValues nested_values;
                    ConstructorOwners nested_owners;
                    const bool factory = child.kind == Expression::Kind::Call || child.kind == Expression::Kind::SumAccess;
                    RegionMoveLowering::TemporaryClassLoan temporary{nullptr, {}};
                    if (child.kind == Expression::Kind::RecordConstruct)
                        collect_constructor(child, nested, nested_values, nested_owners);
                    else if (factory) {
                        if (!region_moves.borrow_temporary_class)
                            throw std::runtime_error("nested constructor factory lacks owned result lowering");
                        temporary = region_moves.borrow_temporary_class(child);
                    }
                    std::size_t leaf_index = 0;
                    std::size_t array_index = 0;
                    for (const auto& leaf : nested.fields) {
                        const auto key = field_key(original->name, leaf.name);
                        llvm::Value* value = nullptr;
                        if (child.kind == Expression::Kind::RecordConstruct) {
                            if (leaf.int_array) {
                                const auto& owner = require_native_entry(nested_owners, leaf.name,
                                    "inline nested constructor array owner");
                                value = builder.CreateLoad(i64, owner_place(owner));
                                owners.emplace(key, owner);
                            } else {
                                value = lower(*leaf.initializer_expression, builder, i64, nested_values,
                                    no_fields, declarations, &region_moves);
                            }
                        } else if (factory) {
                            auto* address = builder.CreateStructGEP(class_types.at(nested.name),
                                temporary.slot, static_cast<unsigned>(leaf_index));
                            value = builder.CreateLoad(i64, address);
                            if (leaf.int_array) {
                                const auto name = "$nested.factory." + std::to_string(next_array_shadow) + "." +
                                    std::to_string(i) + "." + key;
                                if (!storage.emplace(name, address).second ||
                                        !array_failure_places.emplace(name, temporary.array_shadows.at(array_index++)).second)
                                    throw std::runtime_error("nested factory ownership place collision");
                                owners.emplace(key, name);
                            }
                        } else {
                            const auto source = field_key(child.name, leaf.name);
                            value = builder.CreateLoad(i64, field_storage.at(source));
                            if (leaf.int_array) owners.emplace(key, source);
                        }
                        ++leaf_index;
                        auto* slot = builder.CreateAlloca(i64, nullptr, "nested.return.argument");
                        builder.CreateStore(value, slot);
                        values.emplace(key, slot);
                    }
                    continue;
                }
                llvm::Value* value = nullptr;
                if (original && original->int_array && child.kind == Expression::Kind::ArrayConstruct) {
                    const auto owner = "$inline.array." + std::to_string(next_array_shadow);
                    value = new_checked_array(owner);
                    storage.emplace(owner, array_failure_places.at(owner));
                    owners.emplace(original->name, owner);
                } else {
                    if (original && original->int_array) owners.emplace(original->name, child.name);
                    value = lower(argument, builder, i64, storage, field_storage, declarations, &region_moves);
                }
                auto* address = builder.CreateAlloca(i64, nullptr, "owning.return.argument");
                builder.CreateStore(value, address);
                values.emplace(flattened.constructor_parameters.at(i), address);
            }
            for (const auto& field : flattened.fields) {
                if (!field.int_array || owners.count(field.name)) continue;
                if (field.constructor_argument)
                    throw std::runtime_error("owning constructor lacks declared array argument");
                const auto owner = "$default.array." + std::to_string(next_array_shadow);
                new_checked_array(owner);
                storage.emplace(owner, array_failure_places.at(owner));
                owners.emplace(field.name, owner);
            }
        };
        region_moves.guest_frame_exhausted = guest_frame_exhausted;
        region_moves.guest_frame_failed_return = frame_failed;

        region_moves.record_facts = &record_facts;
        region_moves.borrow_temporary_class = [&](const Expression& fresh) -> RegionMoveLowering::TemporaryClassLoan {
            if (fresh.resolved_class.empty())
                throw std::runtime_error("temporary class loan lacks typed nominal result");
            const auto& cls = *record_classes.at(fresh.resolved_class);
            auto* shape = class_types.at(cls.name);
            auto* slot = entry_alloca(builder, shape, nullptr, "temporary.class.loan");
            RegionMoveLowering::TemporaryClassLoan result{slot, {}};
            const bool owning = layouts.requires_owned_result(cls.name);
            for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                if (!cls.fields[i].int_array) continue;
                if (!array_region || !array_handle_shadows || next_array_shadow >= array_owner_count)
                    throw std::runtime_error("temporary class loan lacks lexical array rollback authority");
                auto* address = builder.CreateStructGEP(shape, slot, static_cast<unsigned>(i));
                builder.CreateStore(llvm::ConstantInt::get(i64, 0), address);
                llvm::IRBuilder<> shadow_slots(llvm::cast<llvm::Instruction>(array_handle_shadows)->getNextNode());
                auto* shadow = shadow_slots.CreateGEP(i64, array_handle_shadows,
                    llvm::ConstantInt::get(i64, next_array_shadow++), "temporary.class.loan.shadow");
                result.array_shadows.push_back(shadow);
            }
            if (owning && fresh.kind == Expression::Kind::RecordConstruct &&
                    !layouts.at(cls.name).owns_arrays && layouts.at(cls.name).subobjects.empty()) {
                // A new object without arrays is built in the slot itself.
                ConstructorValues values;
                ConstructorOwners owners;
                collect_constructor(fresh, cls, values, owners);
                for (std::size_t i = 0; i < cls.fields.size(); ++i)
                    builder.CreateStore(lower(*cls.fields[i].initializer_expression, builder, i64,
                            values, no_fields, declarations, &region_moves),
                        builder.CreateStructGEP(shape, slot, static_cast<unsigned>(i)));
            } else if (owning) {
                if (fresh.kind != Expression::Kind::Call && fresh.kind != Expression::Kind::SumAccess)
                    throw std::runtime_error("temporary owning class loan requires an owning factory result");
                RegionMoveLowering forwarding = region_moves;
                forwarding.result_destination = slot;
                forwarding.result_region = array_region ? array_region :
                    llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(native_ptr));
                lower(fresh, builder, i64, storage, field_storage, declarations, &forwarding);
                std::size_t k = 0;
                for (std::size_t i = 0; i < cls.fields.size(); ++i)
                    if (cls.fields[i].int_array)
                        builder.CreateStore(builder.CreateLoad(i64,
                            builder.CreateStructGEP(shape, slot, static_cast<unsigned>(i))), result.array_shadows.at(k++));
            } else {
                auto* record = lower(fresh, builder, i64, storage, field_storage, declarations, &region_moves);
                auto* schema = llvm::ConstantInt::get(i64, record_schemas.at(cls.name));
                builder.CreateCall(record_check, {record, schema});
                for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                    auto* value = builder.CreateCall(record_get, {record, schema, llvm::ConstantInt::get(i64, i)});
                    builder.CreateStore(value, builder.CreateStructGEP(shape, slot, static_cast<unsigned>(i)));
                }
            }
            return result;
        };
        // Append an affine nominal value by publishing its scalar record
        // and adopting the complete child-array ownership forest atomically.
        // Fresh constructors, owned factories and explicit named moves use
        // the same typed flattened layout and initialized cleanup shadows.
        region_moves.add_owned_element = [&](const Expression& input, llvm::Value* destination_region,
                                                llvm::Value* parent_handle) -> llvm::Value* {
            if (!input.owned_array_element || input.resolved_class.empty())
                throw std::runtime_error("owning array append lacks a typed owner expression");
            const auto& cls = *record_classes.at(input.resolved_class);
            const Expression& payload = input.kind == Expression::Kind::Take ? *input.left : input;
            const bool factory = payload.kind == Expression::Kind::Call || payload.kind == Expression::Kind::SumAccess;
            ConstructorValues parameters;
            ConstructorOwners sources;
            RegionMoveLowering::TemporaryClassLoan temporary{nullptr, {}};
            if (payload.kind == Expression::Kind::RecordConstruct)
                collect_constructor(payload, cls, parameters, sources);
            else if (factory)
                temporary = region_moves.borrow_temporary_class(payload);
            else if (payload.kind != Expression::Kind::Variable)
                throw std::runtime_error("owning array append requires fresh or transferred class payload");
            auto* values = entry_alloca(builder, i64, llvm::ConstantInt::get(i64, cls.fields.size()), "array.element.fields");
            auto* child_places = entry_alloca(builder, loan_ptr, llvm::ConstantInt::get(i64, cls.fields.size()), "array.element.child.places");
            std::vector<llvm::Value*> shadows;
            std::size_t child_count = 0;
            std::uint64_t writable_mask = 0;
            for (std::size_t k = 0; k < cls.fields.size(); ++k) {
                const auto& field = cls.fields[k];
                llvm::Value* place = nullptr;
                llvm::Value* value = nullptr;
                if (factory) {
                    place = builder.CreateStructGEP(class_types.at(cls.name), temporary.slot, static_cast<unsigned>(k));
                    value = builder.CreateLoad(i64, place);
                    if (field.int_array) shadows.push_back(temporary.array_shadows.at(child_count));
                } else if (payload.kind == Expression::Kind::Variable || field.int_array) {
                    const auto key = payload.kind == Expression::Kind::Variable
                        ? field_key(payload.name, field.name) : sources.at(field.name);
                    place = owner_place(key);
                    value = builder.CreateLoad(i64, place);
                    if (field.int_array) shadows.push_back(array_failure_places.at(key));
                } else {
                    value = lower(*field.initializer_expression, builder, i64, parameters, no_fields, declarations, &region_moves);
                }
                if (field.int_array) {
                    builder.CreateStore(place, builder.CreateGEP(loan_ptr, child_places,
                        llvm::ConstantInt::get(i64, child_count++)));
                } else if (!field.final_field) {
                    writable_mask |= std::uint64_t{1} << k;
                }
                builder.CreateStore(value, builder.CreateGEP(i64, values, llvm::ConstantInt::get(i64, k)));
            }
            const auto mutable_record = module.getOrInsertFunction("ores_record_new_mutable",
                llvm::FunctionType::get(i64, {i64,i64,native_ptr,i64}, false));
            auto* record = builder.CreateCall(mutable_record,
                {llvm::ConstantInt::get(i64, record_schemas.at(cls.name)), llvm::ConstantInt::get(i64, cls.fields.size()),
                 values, llvm::ConstantInt::get(i64, writable_mask)}, "array.element.record");
            auto* record_ok = llvm::BasicBlock::Create(context, "array.element.record.ok", function);
            auto* failed = llvm::BasicBlock::Create(context, "array.element.record.error", function);
            builder.CreateCondBr(builder.CreateICmpNE(record, llvm::ConstantInt::get(i64, 0)), record_ok, failed);
            builder.SetInsertPoint(failed);
            builder.CreateStore(builder.getInt32(2), array_failure_status);
            builder.CreateBr(array_failure);
            builder.SetInsertPoint(record_ok);
            llvm::Value* status = nullptr;
            if (child_count) {
                if (!array_region) throw std::runtime_error("owning array element has no child ownership region");
                auto adopt = module.getOrInsertFunction("oreslang_int_array_try_add_owned_from_region",
                    llvm::FunctionType::get(builder.getInt32Ty(),
                        {native_ptr,native_ptr,i64,i64,i64,native_ptr}, false));
                status = builder.CreateCall(adopt, {array_region, destination_region, parent_handle, record,
                    llvm::ConstantInt::get(i64, child_count), child_places}, "array.element.adopt.status");
            } else {
                status = builder.CreateCall(arrayAdd, {destination_region, parent_handle, record}, "array.element.add.status");
            }
            auto* ok = llvm::BasicBlock::Create(context, "array.element.added", function);
            auto* denied = llvm::BasicBlock::Create(context, "array.element.add.denied", function);
            builder.CreateCondBr(builder.CreateICmpEQ(status, builder.getInt32(0)), ok, denied);
            builder.SetInsertPoint(denied);
            builder.CreateStore(status, array_failure_status);
            builder.CreateBr(array_failure);
            builder.SetInsertPoint(ok);
            for (auto* shadow : shadows) builder.CreateStore(llvm::ConstantInt::get(i64, 0), shadow);
            return llvm::ConstantInt::get(i64, 0);
        };
        std::unordered_map<std::string, const NativeSumType*> nominal_sum_owners;
        region_moves.nominal_sum_owners = &nominal_sum_owners;
        region_moves.pack_nominal_sum = [&](const Expression& input, const NativeSumType& sum) -> llvm::Value* {
            const auto& cls = *record_classes.at(sum.value_class);
            const Expression& payload = input.kind == Expression::Kind::Take ? *input.left : input;
            auto* values = entry_alloca(builder, i64, llvm::ConstantInt::get(i64, cls.fields.size()), "nominal.sum.payload");
            auto* indices = entry_alloca(builder, i64, llvm::ConstantInt::get(i64, cls.fields.size()), "nominal.sum.indices");
            auto* source_places = entry_alloca(builder, loan_ptr, llvm::ConstantInt::get(i64, cls.fields.size()), "nominal.sum.sources");
            auto* dest_places = entry_alloca(builder, loan_ptr, llvm::ConstantInt::get(i64, cls.fields.size()), "nominal.sum.destinations");
            ConstructorValues parameters;
            ConstructorOwners sources;
            if (payload.kind == Expression::Kind::RecordConstruct)
                collect_constructor(payload, cls, parameters, sources);
            else if (payload.kind != Expression::Kind::Variable && payload.kind != Expression::Kind::Call &&
                    payload.kind != Expression::Kind::SumAccess)
                throw std::runtime_error("nominal sum payload lacks owning constructor or factory");
            const bool direct_call = payload.kind == Expression::Kind::Call || payload.kind == Expression::Kind::SumAccess;
            const std::size_t count = std::count_if(cls.fields.begin(), cls.fields.end(),
                [](const ClassField& field) { return field.int_array; });
            llvm::Value* dedicated_region = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(native_ptr));
            auto fail_with = [&](llvm::Value* status) {
                if (array_failure && array_failure_status) {
                    builder.CreateStore(status, array_failure_status);
                    builder.CreateBr(array_failure);
                } else {
                    auto panic = module.getOrInsertFunction("abort", llvm::FunctionType::get(builder.getVoidTy(), false));
                    builder.CreateCall(panic); builder.CreateUnreachable();
                }
            };
            std::vector<llvm::Value*> cleanup_shadows;
            std::size_t index = 0;
            for (std::size_t k = 0; k < cls.fields.size(); ++k) {
                const auto& field = cls.fields[k];
                auto* address = builder.CreateGEP(i64, values, llvm::ConstantInt::get(i64, k));
                if (field.int_array) {
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0), address);
                    builder.CreateStore(llvm::ConstantInt::get(i64, k),
                        builder.CreateGEP(i64, indices, llvm::ConstantInt::get(i64, index)));
                    if (!direct_call) {
                        const auto key = payload.kind == Expression::Kind::Variable
                            ? field_key(payload.name, field.name) : sources.at(field.name);
                        builder.CreateStore(owner_place(key), builder.CreateGEP(loan_ptr, source_places,
                            llvm::ConstantInt::get(i64, index)));
                        builder.CreateStore(address, builder.CreateGEP(loan_ptr, dest_places,
                            llvm::ConstantInt::get(i64, index)));
                        cleanup_shadows.push_back(array_failure_places.at(key));
                    }
                    ++index;
                } else if (!direct_call) {
                    auto* value = payload.kind == Expression::Kind::Variable
                        ? builder.CreateLoad(i64, field_storage.at(field_key(payload.name, field.name)))
                        : lower(*field.initializer_expression, builder, i64, parameters, no_fields, declarations, &region_moves);
                    builder.CreateStore(value, address);
                }
            }
            if (count) {
                auto* out = entry_alloca(builder, native_ptr, nullptr, "nominal.sum.region.out");
                auto* status = open_array_region(builder, out, "nominal.sum.open.status");
                auto* ok = llvm::BasicBlock::Create(context, "nominal.sum.region.open", function);
                auto* denied = llvm::BasicBlock::Create(context, "nominal.sum.region.denied", function);
                builder.CreateCondBr(builder.CreateICmpEQ(status, builder.getInt32(0)), ok, denied);
                builder.SetInsertPoint(denied); fail_with(status);
                builder.SetInsertPoint(ok); dedicated_region = builder.CreateLoad(native_ptr, out);
            }
            if (direct_call) {
                if (layouts.requires_owned_result(cls.name)) {
                    RegionMoveLowering payload_moves = region_moves;
                    payload_moves.result_destination = values;
                    payload_moves.result_region = dedicated_region;
                    payload_moves.status_results = nullptr; // the status is checked right here
                    auto* status = lower(payload, builder, i64, storage, field_storage, declarations, &payload_moves);
                    auto* ok = llvm::BasicBlock::Create(context, "nominal.sum.payload.ready", function);
                    auto* denied = llvm::BasicBlock::Create(context, "nominal.sum.payload.denied", function);
                    builder.CreateCondBr(builder.CreateICmpEQ(status, llvm::ConstantInt::get(i64, 0)), ok, denied);
                    builder.SetInsertPoint(denied);
                    if (count) builder.CreateCall(arrayClose, {dedicated_region});
                    fail_with(builder.CreateTrunc(status, builder.getInt32Ty()));
                    builder.SetInsertPoint(ok);
                } else {
                    auto* record = lower(payload, builder, i64, storage, field_storage, declarations, &region_moves);
                    for (std::size_t k = 0; k < cls.fields.size(); ++k) {
                        auto* value = builder.CreateCall(record_get,
                            {record, llvm::ConstantInt::get(i64, record_schemas.at(cls.name)), llvm::ConstantInt::get(i64, k)});
                        builder.CreateStore(value, builder.CreateGEP(i64, values, llvm::ConstantInt::get(i64, k)));
                    }
                }
            } else if (count) {
                if (!array_region) throw std::runtime_error("nominal sum payload source has no lexical region");
                auto* status = builder.CreateCall(arrayTransferMany, {array_region, dedicated_region,
                    llvm::ConstantInt::get(i64, count), dest_places, source_places}, "nominal.sum.transfer.status");
                auto* ok = llvm::BasicBlock::Create(context, "nominal.sum.transferred", function);
                auto* denied = llvm::BasicBlock::Create(context, "nominal.sum.transfer.denied", function);
                builder.CreateCondBr(builder.CreateICmpEQ(status, builder.getInt32(0)), ok, denied);
                builder.SetInsertPoint(denied);
                builder.CreateCall(arrayClose, {dedicated_region});
                fail_with(status);
                builder.SetInsertPoint(ok);
                for (auto* shadow : cleanup_shadows) builder.CreateStore(llvm::ConstantInt::get(i64, 0), shadow);
            }
            const bool option = sum.kind == NativeSumType::Kind::Option;
            auto pack = module.getOrInsertFunction("ores_owned_sum_pack",
                llvm::FunctionType::get(i64,{i64,i64,i64,i64,i64,native_ptr,native_ptr,i64,native_ptr},false));
            auto* handle = builder.CreateCall(pack, {
                llvm::ConstantInt::get(i64, record_schemas.at(sum.name)), llvm::ConstantInt::get(i64, option ? 2 : 3),
                llvm::ConstantInt::get(i64, option ? 1 : 0), llvm::ConstantInt::get(i64, record_schemas.at(cls.name)),
                llvm::ConstantInt::get(i64, cls.fields.size()), values, dedicated_region,
                llvm::ConstantInt::get(i64, count), indices}, "nominal.sum.owner");
            auto* ok = llvm::BasicBlock::Create(context, "nominal.sum.packed", function);
            auto* denied = llvm::BasicBlock::Create(context, "nominal.sum.pack.denied", function);
            builder.CreateCondBr(builder.CreateICmpNE(handle, llvm::ConstantInt::get(i64, 0)), ok, denied);
            builder.SetInsertPoint(denied); fail_with(builder.getInt32(2));
            builder.SetInsertPoint(ok);
            return handle;
        };
        std::unordered_map<std::string, llvm::Value*> source_task_handles;
        for (const auto& task : fn.source_tasks) {
            if (!has_source_tasks || !task.result)
                throw std::runtime_error(
                    "source Task<int> lacks runtime/result lowering");
            auto* producer = llvm::Function::Create(
                llvm::FunctionType::get(i64, {}, false),
                llvm::Function::InternalLinkage,
                function->getName().str() + ".task." + task.name + ".producer",
                module);
            llvm::IRBuilder<> producer_builder(
                llvm::BasicBlock::Create(
                    context, "entry", producer));
            const std::unordered_map<std::string, llvm::Value*> no_storage;
            const std::unordered_map<std::string, llvm::Value*> no_fields;
            auto* produced = lower(
                *task.result, producer_builder, i64,
                no_storage, no_fields, declarations);
            producer_builder.CreateRet(produced);
            source_task_handles.emplace(
                task.name,
                builder.CreateCall(
                    taskStart,
                    {builder.CreatePointerCast(
                        producer, native_ptr,
                        task.name + ".task.producer.abi")},
                    task.name + ".task.handle"));
        }
        for (const auto& pipeline : fn.future_pipelines) {
            const std::uint64_t authority =
                future_pipeline_authority_fingerprint(pipeline);
            if (!has_source_tasks || pipeline.plans.empty() ||
                    pipeline.stages.empty() || !pipeline.ownership_admitted ||
                    pipeline.ownership_authority_fingerprint == 0 ||
                    pipeline.ownership_authority_fingerprint != authority)
                throw std::runtime_error(
                    "source Future<int> pipeline lacks exact post-ownership lowering authority");
            auto* producer = llvm::Function::Create(
                llvm::FunctionType::get(i64, {}, false),
                llvm::Function::InternalLinkage,
                function->getName().str() + ".future." + pipeline.name +
                    (pipeline.root_consumed ? ".consumed.producer"
                                            : ".borrowed.producer"),
                module);
            llvm::IRBuilder<> producer_builder(
                llvm::BasicBlock::Create(context, "entry", producer));
            llvm::Value* produced = producer_builder.CreateCall(
                declarations.at(native_function_slot(
                    pipeline.producer_function, 0)));
            for (const auto& stage_name : pipeline.stages) {
                produced = producer_builder.CreateCall(
                    declarations.at(native_function_slot(stage_name, 1)),
                    {produced},
                    pipeline.name + "." + stage_name + ".value");
            }
            producer_builder.CreateRet(produced);
            source_task_handles.emplace(
                pipeline.name,
                builder.CreateCall(
                    taskStart,
                    {builder.CreatePointerCast(
                        producer, native_ptr,
                        pipeline.name + ".future.producer.abi")},
                    pipeline.name + ".future.handle"));
        }

        // A named class loan is another name for the owner's slots. Nothing is
        // copied or allocated, and nothing has to be released.
        auto renamed = [](const std::string& key, const std::string& from, const std::string& to) {
            return key == from ? to
                : key.compare(0, from.size() + 1, from + ".") == 0 ? to + key.substr(from.size()) : std::string();
        };
        auto alias_class = [&](const LocalBinding& loan) {
            const std::string& owner = loan.initializer->left->name;
            for (auto* places : {&storage, &field_storage, &class_array_regions, &array_failure_places}) {
                std::vector<std::pair<std::string, llvm::Value*>> names;
                for (const auto& place : *places)
                    if (auto key = renamed(place.first, owner, loan.name); !key.empty())
                        names.emplace_back(std::move(key), place.second);
                for (auto& name : names)
                    if (!places->insert(std::move(name)).second)
                        throw std::runtime_error("native class loan name is already in use");
            }
            std::vector<std::string> arrays;
            for (const auto& key : array_field_keys)
                if (auto name = renamed(key, owner, loan.name); !name.empty()) arrays.push_back(std::move(name));
            array_field_keys.insert(arrays.begin(), arrays.end());
        };
        auto forget_class_alias = [&](const std::string& loan) {
            for (auto* places : {&storage, &field_storage, &class_array_regions, &array_failure_places})
                for (auto it = places->begin(); it != places->end();)
                    it = renamed(it->first, loan, loan).empty() ? std::next(it) : places->erase(it);
            for (auto it = array_field_keys.begin(); it != array_field_keys.end();)
                it = renamed(*it, loan, loan).empty() ? std::next(it) : array_field_keys.erase(it);
        };
        for (const auto& binding : fn.locals) {
            cover(binding.coverage_site);
            if (binding.int_array) {
                llvm::Value* split_source = nullptr;
                llvm::Value* split_delimiter = nullptr;
                if (binding.initializer) {
                    const Expression& split = *binding.initializer;
                    if (split.kind != Expression::Kind::ArrayCall ||
                            split.name != "split_literal" || !split.left ||
                            split.arguments.size() != 1 ||
                            binding.array_element_type != ScalarType::String)
                        throw std::runtime_error("unchecked native owned String split initializer");
                    // Preserve lexical evaluation of String expressions
                    // before allocating the output array.
                    split_source = lower(*split.left, builder, i64,
                        storage, field_storage, declarations, &region_moves);
                    split_delimiter = lower(*split.arguments.front(), builder, i64,
                        storage, field_storage, declarations, &region_moves);
                }
                llvm::Value* handle = new_checked_array(binding.name);
                if (binding.initializer) {
                    if (!array_region || !array_failure || !array_failure_status)
                        throw std::runtime_error("native String split has no owned array region");
                    auto split_call = module.getOrInsertFunction(
                        "ores_string_split_literal",
                        llvm::FunctionType::get(llvm::Type::getInt32Ty(context),
                            {native_ptr, i64, i64, i64}, false));
                    auto* status = builder.CreateCall(split_call,
                        {array_region, handle, split_source, split_delimiter},
                        binding.name + ".split.status");
                    auto* ok = llvm::BasicBlock::Create(context,
                        binding.name + ".split.ok", function);
                    auto* denied = llvm::BasicBlock::Create(context,
                        binding.name + ".split.denied", function);
                    builder.CreateCondBr(builder.CreateICmpEQ(status,
                        llvm::ConstantInt::get(status->getType(), 0)), ok, denied);
                    builder.SetInsertPoint(denied);
                    builder.CreateStore(status, array_failure_status);
                    builder.CreateBr(array_failure);
                    builder.SetInsertPoint(ok);
                }
                llvm::Value* slot = builder.CreateAlloca(i64, nullptr,
                    binding.name + ".array.owner");
                builder.CreateStore(handle, slot);
                storage.emplace(binding.name, slot);
                lexical_slots.push_back({binding.name, slot, false, 8, true});
                continue;
            }
            if (binding.named_class_loan) {
                alias_class(binding);
                continue;
            }
            if (binding.projected_array_loan) {
                const auto& projection = *binding.initializer->left;
                const auto& cls = *record_classes.at(binding.class_name);
                auto* shape = class_types.at(cls.name);
                auto* slot = builder.CreateAlloca(shape, nullptr, binding.name + ".element.loan");
                const auto bytes = cls.fields.size() * 8;
                native_lifetime_start(builder, slot, bytes);
                auto* token = lower(projection, builder, i64, storage, field_storage, declarations, &region_moves);
                auto* schema = llvm::ConstantInt::get(i64, record_schemas.at(cls.name));
                builder.CreateCall(record_check, {token, schema});
                if (class_owns_arrays(cls.name))
                    class_array_regions.emplace(binding.name, receiver_array_region(*projection.left, &region_moves));
                for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                    auto* address = builder.CreateStructGEP(shape, slot, static_cast<unsigned>(i));
                    const auto key = field_key(binding.name, cls.fields[i].name);
                    auto* value = builder.CreateCall(record_get, {token, schema, llvm::ConstantInt::get(i64, i)});
                    builder.CreateStore(value, address);
                    field_storage.emplace(key, address);
                    if (cls.fields[i].int_array) array_field_keys.insert(key);
                }
                storage.emplace(binding.name, slot);
                register_subobjects(binding.name, cls.name, slot);
                LocalSlot lexical{binding.name, slot, false, bytes};
                lexical.projection_token = token;
                lexical.projection_class = &cls;
                lexical.mutable_projection = binding.owner_mutable;
                lexical_slots.push_back(std::move(lexical));
                continue;
            }
            if (binding.record_view && class_owns_result(binding.class_name)) {
                const auto& cls = *record_classes.at(binding.class_name);
                auto* shape = class_types.at(binding.class_name);
                auto* slot = builder.CreateAlloca(shape, nullptr, binding.name + ".owned.result");
                const auto bytes = cls.fields.size() * 8;
                native_lifetime_start(builder, slot, bytes);
                std::vector<std::string> owned_fields;
                for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                    auto* address = builder.CreateStructGEP(shape, slot, static_cast<unsigned>(i));
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0), address);
                    const auto key = field_key(binding.name, cls.fields[i].name);
                    field_storage.emplace(key, address);
                    if (cls.fields[i].int_array) {
                        if (next_array_shadow >= array_owner_count) throw std::runtime_error("missing owning result cleanup slot");
                        auto* shadow = builder.CreateGEP(i64, array_handle_shadows,
                            llvm::ConstantInt::get(i64, next_array_shadow++));
                        array_failure_places.emplace(key, shadow);
                        array_field_keys.insert(key);
                        owned_fields.push_back(key);
                    }
                }
                RegionMoveLowering call_moves = region_moves;
                call_moves.result_destination = slot;
                call_moves.result_region = array_region ? array_region : llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(native_ptr));
                lower(*binding.initializer, builder, i64, storage, field_storage, declarations, &call_moves);
                for (const auto& key : owned_fields)
                    builder.CreateStore(builder.CreateLoad(i64, field_storage.at(key)), array_failure_places.at(key));
                storage.emplace(binding.name, slot);
                if (!owned_fields.empty()) class_array_regions.emplace(binding.name, array_region);
                register_subobjects(binding.name, binding.class_name, slot);
                lexical_slots.push_back({binding.name, slot, false, bytes, false, std::move(owned_fields)});
                continue;
            }
            if (binding.record_view) {
                const auto& cls = *record_classes.at(binding.class_name);
                auto* shape = class_types.at(binding.class_name);
                auto* slot = builder.CreateAlloca(shape, nullptr, binding.name + ".record.view");
                const auto bytes = cls.fields.size() * 8;
                native_lifetime_start(builder, slot, bytes);
                auto* handle = lower(*binding.initializer, builder, i64, storage, field_storage, declarations, &region_moves);
                builder.CreateCall(record_check, {handle, llvm::ConstantInt::get(i64, record_schemas.at(cls.name))});
                for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                    auto* value = builder.CreateCall(record_get, {handle,
                        llvm::ConstantInt::get(i64, record_schemas.at(cls.name)), llvm::ConstantInt::get(i64, i)});
                    auto* address = builder.CreateStructGEP(shape, slot, static_cast<unsigned>(i));
                    builder.CreateStore(value, address);
                    field_storage.emplace(field_key(binding.name, cls.fields[i].name), address);
                }
                storage.emplace(binding.name, slot);
                register_subobjects(binding.name, binding.class_name, slot);
                lexical_slots.push_back({binding.name, slot, false, bytes});
                continue;
            }
            if (binding.new_class || binding.move_class) {
                if (actor_region_v1) {
                    if (!binding.new_class || binding.move_class)
                        throw std::runtime_error("actor-region-v1 requires a fresh immutable class owner");
                    const auto& cls = flat_classes.at(binding.class_name);
                    const std::uint32_t object_bytes =
                        static_cast<std::uint32_t>(cls.fields.size() * sizeof(std::int64_t));
                    auto* i32 = llvm::Type::getInt32Ty(context);
                    llvm::Value* offset_slot = builder.CreateAlloca(
                        i32, nullptr, binding.name + ".actor.region.offset.slot");
                    llvm::Value* offset = builder.CreateCall(
                        actorRegionGuestAlloc,
                        {llvm::ConstantInt::get(i32, object_bytes)},
                        binding.name + ".actor.region.alloc");
                    builder.CreateStore(offset, offset_slot);
                    storage.emplace(binding.name, offset_slot);
                    for (std::size_t field_index = 0; field_index < cls.fields.size(); ++field_index) {
                        const auto& field = cls.fields[field_index];
                        if (!field.initializer_expression)
                            throw std::runtime_error("actor-region-v1 class field initializer missing");
                        const std::uint32_t byte_offset =
                            static_cast<std::uint32_t>(field_index * sizeof(std::int64_t));
                        const std::unordered_map<std::string, llvm::Value*> no_fields;
                        llvm::Value* initial = lower(*field.initializer_expression,
                            builder, i64, no_fields, no_fields, declarations, &region_moves);
                        builder.CreateCall(actorRegionGuestWrite,
                            {offset, llvm::ConstantInt::get(i32, byte_offset), initial});
                        actor_region_fields.emplace(field_key(binding.name, field.name),
                            ActorRegionFieldLowering{offset_slot, byte_offset});
                    }
                    const std::uint64_t object_size =
                        static_cast<std::uint64_t>(cls.fields.size() * sizeof(std::int64_t));
                    lexical_slots.push_back({binding.name, offset_slot, false,
                        object_size, false, {}, true});
                    continue;
                }
                if (class_has_arrays.at(binding.class_name))
                    class_array_regions.emplace(binding.name, binding.move_class
                        ? class_array_regions.at(binding.move_source) : array_region);
                llvm::StructType* shape = class_types.at(binding.class_name);
                llvm::Value* slot = builder.CreateAlloca(shape, nullptr, binding.name + ".record");
                const auto* cls = &flat_classes.at(binding.class_name);
                // Resolve constructor arguments while caller storage is live;
                // never expose private parameter slots as class fields.
                std::unordered_map<std::string, llvm::Value*> ctor_storage;
                std::unordered_map<std::string, std::string> ctor_sources;
                if (binding.new_class) {
                    if (binding.constructor_arguments.size() != cls->constructor_parameters.size())
                        throw std::runtime_error("native class constructor argument arity mismatch");
                    for (std::size_t ai = 0; ai < binding.constructor_arguments.size(); ++ai) {
                        const auto* source_field = constructor_field(layouts.source(binding.class_name), ai);
                        const auto& original_argument = *binding.constructor_arguments[ai];
                        const auto& source_argument = original_argument.kind == Expression::Kind::Take ? *original_argument.left : original_argument;
                        if (source_field && !source_field->class_name.empty()) {
                            if (source_argument.kind != Expression::Kind::Variable) throw std::runtime_error("nested constructor lacks named owner");
                            for (const auto& leaf : layouts.at(source_field->class_name).leaves) {
                                const auto destination = field_key(source_field->name, leaf.path);
                                const auto source_key = field_key(source_argument.name, leaf.path);
                                auto* value = builder.CreateLoad(i64, field_storage.at(source_key));
                                auto* snapshot = builder.CreateAlloca(i64, nullptr, "nested.constructor.snapshot");
                                builder.CreateStore(value, snapshot); ctor_storage.emplace(destination, snapshot);
                                ctor_sources.emplace(destination, source_key);
                            }
                            continue;
                        }
                        if (source_field && source_field->int_array) ctor_sources.emplace(source_field->name, source_argument.name);
                        llvm::Value* value = lower(*binding.constructor_arguments[ai],
                            builder, i64, storage, field_storage, declarations, &region_moves);
                        llvm::Value* arg_slot = builder.CreateAlloca(i64, nullptr,
                            binding.name + ".constructor." + cls->constructor_parameters[ai]);
                        builder.CreateStore(value, arg_slot);
                        ctor_storage.emplace(cls->constructor_parameters[ai], arg_slot);
                    }
                }
                const std::uint64_t bytes = static_cast<std::uint64_t>(cls->fields.size()) * 8;
                native_lifetime_start(builder, slot, bytes);
                // Prepare before publishing class field addresses. On any
                // failure the checked cleanup reads only initialized shadows,
                // never uninitialized class field storage.
                std::vector<std::pair<std::string, llvm::Value*>> staged_fields;
                std::vector<std::string> owned_fields;
                for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                    const ClassField& item = cls->fields[i];
                    llvm::Value* address = builder.CreateStructGEP(shape, slot,
                        static_cast<unsigned>(i), binding.name + "." + item.name);
                    llvm::Value* initial = nullptr;
                    if (item.int_array) {
                        if (binding.new_class && item.constructor_argument) {
                            const auto source_key = ctor_sources.at(item.name);
                            initial = builder.CreateLoad(i64, ctor_storage.at(item.name));
                            auto* previous = storage.count(source_key) ? storage.at(source_key) : field_storage.at(source_key);
                            builder.CreateStore(llvm::ConstantInt::get(i64, 0), previous);
                            array_failure_places.emplace(field_key(binding.name, item.name), array_failure_places.at(source_key));
                        } else if (binding.new_class) {
                            initial = new_checked_array(binding.name + "." + item.name);
                        } else {
                            // Unique whole-class rt take: transfer the token
                            // into the new owner and disarm the original.
                            // No fallible allocation occurs during the move.
                            llvm::Value* previous = field_storage.at(
                                field_key(binding.move_source, item.name));
                            initial = builder.CreateLoad(i64, previous,
                                binding.move_source + "." + item.name + ".move.handle");
                            builder.CreateStore(initial, address);
                            builder.CreateStore(llvm::ConstantInt::get(i64, 0), previous);
                            array_failure_places.emplace(field_key(binding.name, item.name),
                                array_failure_places.at(field_key(binding.move_source, item.name)));
                        }
                        owned_fields.push_back(field_key(binding.name, item.name));
                    } else {
                        if (binding.new_class) {
                            if (!item.initializer_expression)
                                throw std::runtime_error("native class scalar initializer is missing");
                            const std::unordered_map<std::string, llvm::Value*> no_fields;
                            initial = lower(*item.initializer_expression, builder, i64,
                                ctor_storage, no_fields, declarations, &region_moves);
                        } else {
                            initial = builder.CreateLoad(i64,
                                field_storage.at(field_key(binding.move_source, item.name)),
                                binding.move_source + "." + item.name + ".take");
                        }
                    }
                    if (!item.int_array || binding.new_class)
                        builder.CreateStore(initial, address);
                    staged_fields.emplace_back(field_key(binding.name, item.name), address);
                }
                for (const auto& field : staged_fields)
                    field_storage.emplace(field.first, field.second);
                for (const auto& name : owned_fields)
                    array_field_keys.insert(name);
                storage.emplace(binding.name, slot);
                register_subobjects(binding.name, binding.class_name, slot);
                lexical_slots.push_back({binding.name, slot, false, bytes, false,
                                         std::move(owned_fields)});
                continue;
            }
            llvm::Value* initial = nullptr;
            if (!binding.task_await_name.empty() ||
                    !binding.future_await_name.empty()) {
                const std::string& awaited = !binding.task_await_name.empty()
                    ? binding.task_await_name
                    : binding.future_await_name;
                const auto task = source_task_handles.find(awaited);
                if (task == source_task_handles.end())
                    throw std::runtime_error(
                        "Task/Future<int> await lost runtime handle");
                initial = builder.CreateCall(
                    taskAwait, {task->second},
                    binding.name + (!binding.task_await_name.empty()
                        ? ".task.awaited" : ".future.awaited"));
            } else {
                if (!binding.initializer)
                    throw std::runtime_error(
                        "native scalar local lacks initializer");
                initial = lower(
                    *binding.initializer, builder, i64, storage,
                    field_storage, declarations, &region_moves);
            }
            llvm::Value* slot = nullptr;
            if (binding.heap_owned) {
                // Store only an opaque, generation-checked lifetime token.
                // No raw region payload pointer crosses into guest LLVM IR.
                llvm::Value* handle = builder.CreateCall(regionNew,
                    {region, initial}, binding.name + ".owned.handle");
                slot = builder.CreateAlloca(i64, nullptr, binding.name + ".owned.handle.slot");
                builder.CreateStore(handle, slot);
                if (array_owner_count)
                    builder.CreateStore(handle, owned_failure_handles.at(binding.name));
                llvm::Value* live = builder.CreateAlloca(builder.getInt1Ty(), nullptr,
                    binding.name + ".owned.live");
                builder.CreateStore(builder.getTrue(), live);
                owned_live_flags.emplace(binding.name, live);
            } else {
                slot = builder.CreateAlloca(i64, nullptr, binding.name + ".stack.owned");
                native_lifetime_start(builder, slot, 8);
                builder.CreateStore(initial, slot);
            }
            storage.emplace(binding.name, slot);
            const auto* sum = binding.sum_type.empty() ? nullptr : &native_sum(source, binding.sum_type);
            if (sum && !sum->value_class.empty()) {
                nominal_sum_owners.emplace(binding.name, sum);
                lexical_slots.push_back({binding.name, slot, binding.heap_owned, 8, false, {}, false, sum});
            } else {
                lexical_slots.push_back({binding.name, slot, binding.heap_owned, 8});
            }
        }
        std::vector<const Statement*> deferred_effects;
        std::vector<pending_cleanup_v1::Node> pending_cleanups;
        const auto lower_deferred = [&](const Statement& effect, llvm::IRBuilder<>& at,
                                        const RegionMoveLowering& moves) {
            auto* value = lower(*effect.expression, at, i64, storage, field_storage,
                declarations, &moves);
            if (!effect.receiver.empty())
                at.CreateStore(value, field_storage.at(field_key(effect.receiver, effect.field)));
        };
        auto lower_effect = [&](const Statement& effect) {
            if (effect.kind == Statement::Kind::ScalarWrite) {
                auto* value = lower(*effect.expression, builder, i64, storage, field_storage, declarations, &region_moves);
                builder.CreateStore(value, storage.at(effect.receiver));
                return;
            }
            if (effect.kind == Statement::Kind::ArrayCommitFilled) {
                // OwnershipChecker guarantees a live unique mutable class
                // with exactly four array fields; the class layout fixes
                // their ordering. All inputs are evaluated before staging.
                const auto binding = std::find_if(fn.locals.begin(), fn.locals.end(),
                    [&](const LocalBinding& b) { return b.name == effect.receiver; });
                if (binding == fn.locals.end() || binding->class_name.empty())
                    throw std::runtime_error("filled array commit lacks class owner");
                const auto cls = std::find_if(source.classes.begin(), source.classes.end(),
                    [&](const ClassDecl& item) { return item.name == binding->class_name; });
                if (cls == source.classes.end())
                    throw std::runtime_error("filled array commit lacks class layout");
                std::vector<std::string> owned_fields;
                for (const auto& item : cls->fields)
                    if (item.int_array)
                        owned_fields.push_back(field_key(effect.receiver, item.name));
                if (owned_fields.size() != 4 || effect.array_commit_values.size() != 4 ||
                        !array_handle_shadows || next_array_shadow + 4 > array_owner_count)
                    throw std::runtime_error("unverified filled array commit owners");

                const auto four = llvm::ConstantInt::get(i64, 4);
                llvm::Value* count = lower(*effect.array_commit_length, builder, i64,
                    storage, field_storage, declarations, &region_moves);
                llvm::Value* lengths = builder.CreateAlloca(i64, four, "arrays.commit.lengths");
                llvm::Value* fill = builder.CreateAlloca(i64, four, "arrays.commit.values");
                llvm::Value* dests = builder.CreateAlloca(loan_ptr, four, "arrays.commit.dest.ptrs");
                llvm::Value* sources = builder.CreateAlloca(loan_ptr, four, "arrays.commit.src.ptrs");
                llvm::Value* staged = builder.CreateGEP(i64, array_handle_shadows,
                    llvm::ConstantInt::get(i64, next_array_shadow),
                    "arrays.commit.staged.owners");
                const std::size_t first_stage = next_array_shadow;
                next_array_shadow += 4;
                std::vector<llvm::Value*> previous_shadows;
                for (std::size_t i = 0; i < 4; ++i) {
                    const auto index = llvm::ConstantInt::get(i64, i);
                    llvm::Value* value = lower(*effect.array_commit_values[i],
                        builder, i64, storage, field_storage, declarations, &region_moves);
                    builder.CreateStore(count, builder.CreateGEP(i64, lengths, index));
                    builder.CreateStore(value, builder.CreateGEP(i64, fill, index));
                    builder.CreateStore(field_storage.at(owned_fields[i]),
                        builder.CreateGEP(loan_ptr, dests, index));
                    builder.CreateStore(builder.CreateGEP(i64, array_handle_shadows,
                            llvm::ConstantInt::get(i64, first_stage + i)),
                        builder.CreateGEP(loan_ptr, sources, index));
                    previous_shadows.push_back(array_failure_places.at(owned_fields[i]));
                }

                llvm::Value* status = builder.CreateCall(arrayPrepareFilledMany,
                    {array_region, four, lengths, fill, staged},
                    "arrays.commit.prepare.status");
                llvm::BasicBlock* accepted = llvm::BasicBlock::Create(
                    context, "arrays.commit.prepare.ok", function);
                llvm::BasicBlock* failed = llvm::BasicBlock::Create(
                    context, "arrays.commit.prepare.failure", function);
                builder.CreateCondBr(builder.CreateICmpEQ(status,
                    llvm::ConstantInt::get(status->getType(), 0)), accepted, failed);
                builder.SetInsertPoint(failed);
                builder.CreateStore(status, array_failure_status);
                // ABI contract: failed preparation never modifies staged[] or
                // published class handles. The shared epilogue drops only
                // the original live owners and then closes their region.
                builder.CreateBr(array_failure);
                builder.SetInsertPoint(accepted);
                builder.CreateCall(arrayCommitMany, {array_region, four, dests, sources});
                // IMPORTANT: commit_many disarms *sources[i] = 0. Since we
                // supplied hidden staging shadows as those source slots, the
                // runtime also zeroed our failure-cleanup mirrors. Restore
                // each new owner token from the published destination *after*
                // the infallible native commit and before any further guest
                // operations can fail. Otherwise a later resource failure
                // would leak four live arrays and abort on region_close.
                for (std::size_t i = 0; i < 4; ++i) {
                    llvm::Value* shadow = builder.CreateGEP(i64,
                        array_handle_shadows,
                        llvm::ConstantInt::get(i64, first_stage + i),
                        "arrays.commit.cleanup.owner");
                    llvm::Value* published = builder.CreateLoad(i64,
                        field_storage.at(owned_fields[i]),
                        "arrays.commit.published.owner");
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0),
                        previous_shadows[i]);
                    builder.CreateStore(published, shadow);
                    array_failure_places[owned_fields[i]] = shadow;
                }
            } else if (effect.kind == Statement::Kind::FieldWrite) {
                const std::string target = field_key(effect.receiver, effect.field);
                if (array_field_keys.count(target)) {
                    // OwnershipChecker admitted only a direct take of a live
                    // local array into a mutable field.
                    const Expression& move = *effect.expression;
                    if (move.kind != Expression::Kind::Take || !move.left ||
                            (move.left->kind != Expression::Kind::Variable && move.left->kind != Expression::Kind::Field))
                        throw std::runtime_error("unverified native array field move");
                    const std::string source = native_place_key(*move.left);
                    llvm::Value* original = field_storage.at(target);
                    llvm::Value* lexical = array_handle_address(*move.left, storage, field_storage, &region_moves);
                    auto* zero = llvm::ConstantInt::get(i64, 0);
                    llvm::Value* target_region = require_native_entry(class_array_regions, effect.receiver, "array destination region");
                    llvm::Value* incoming = nullptr;
                    if (target_region == array_region) {
                        incoming = builder.CreateLoad(i64, lexical, source + ".transfer.owner");
                        builder.CreateStore(zero, lexical);
                    } else {
                        // The caller owns the object. Move the array into the
                        // caller's region first: if that fails, the object
                        // still holds its old array.
                        auto* staged = entry_alloca(builder, i64, nullptr, target + ".staged");
                        auto* destinations = entry_alloca(builder, loan_ptr, nullptr, target + ".staged.place");
                        auto* sources = entry_alloca(builder, loan_ptr, nullptr, source + ".place");
                        builder.CreateStore(zero, staged);
                        builder.CreateStore(staged, destinations);
                        builder.CreateStore(lexical, sources);
                        auto* status = builder.CreateCall(arrayTransferMany, {array_region, target_region,
                            llvm::ConstantInt::get(i64, 1), destinations, sources});
                        auto* ok = llvm::BasicBlock::Create(context, "array.field.transferred", function);
                        auto* denied = llvm::BasicBlock::Create(context, "array.field.denied", function);
                        builder.CreateCondBr(builder.CreateICmpEQ(status,
                            llvm::ConstantInt::get(status->getType(), 0)), ok, denied);
                        builder.SetInsertPoint(denied);
                        builder.CreateStore(status, array_failure_status);
                        builder.CreateBr(array_failure);
                        builder.SetInsertPoint(ok);
                        incoming = builder.CreateLoad(i64, staged, source + ".transfer.owner");
                    }
                    // Nothing can fail from here on.
                    builder.CreateStore(zero, array_failure_places.at(source));
                    builder.CreateCall(arrayDrop, {target_region,
                        builder.CreateLoad(i64, original, target + ".replaced.owner")});
                    builder.CreateStore(incoming, original);
                    if (target_region == array_region)
                        builder.CreateStore(incoming, array_failure_places.at(target));
                } else {
                    llvm::Value* updated = lower(*effect.expression, builder, i64,
                        storage, field_storage, declarations, &region_moves);
                    builder.CreateStore(updated, field_storage.at(target));
                }
            } else if (effect.kind == Statement::Kind::TelemetryLogInfo) {
                // The compiler IR call is a real AOT guest callsite. Runtime
                // copies only source-controlled IDs and the bounded literal
                // into its carrier-local ring, never a guest object/handle.
                const auto key = log_key(fn.name, fn.parameters.size(),
                                         effect.telemetry_operation);
                auto found = native_log_sites.find(key);
                if (found == native_log_sites.end() || !telemetryLog.getCallee())
                    throw std::runtime_error("unverified native guest telemetry log site");
                telemetry::SourceId rid{}, sid{};
                if (!telemetry::parse_source_id(
                        found->second.routine_id, telemetry::SourceKind::Routine, rid) ||
                    !telemetry::parse_source_id(
                        found->second.site_id, telemetry::SourceKind::Site, sid))
                    throw std::runtime_error("corrupt checked native log source descriptor");
                auto lane = [](const telemetry::SourceId& id, std::size_t begin) {
                    std::uint64_t result = 0;
                    for (std::size_t k = begin; k < begin + 8; ++k)
                        result = (result << 8) | id.bytes[k];
                    return result;
                };
                auto* literal = native_global_string_ptr(builder, 
                    effect.telemetry_operation, "atto.telemetry.log.literal");
                auto* siteCall = builder.CreateCall(telemetryLog, {
                    llvm::ConstantInt::get(i64, lane(rid, 0)),
                    llvm::ConstantInt::get(i64, lane(rid, 8)),
                    llvm::ConstantInt::get(i64, lane(sid, 0)),
                    llvm::ConstantInt::get(i64, lane(sid, 8)),
                    literal,
                    llvm::ConstantInt::get(i64, effect.telemetry_operation.size())
                }, "atto.telemetry.log.receipt");
                siteCall->setMetadata("atto.source.site_id.v1",
                    llvm::MDNode::get(context, {
                        llvm::MDString::get(context, found->second.site_id)}));
                siteCall->setMetadata("atto.source.routine_id.v1",
                    llvm::MDNode::get(context, {
                        llvm::MDString::get(context, found->second.routine_id)}));
            } else if (effect.kind == Statement::Kind::Call) {
                lower(*effect.expression, builder, i64, storage, field_storage, declarations, &region_moves);
            } else {
                throw std::runtime_error("unsupported native conditional arm");
            }
        };
        std::function<llvm::Value*(const Expression&)> lower_return;
        lower_return = [&](const Expression& expr) -> llvm::Value* {
            if (!owning_return) return lower(expr, builder, i64, storage, field_storage, declarations, &region_moves);
            if (expr.kind == Expression::Kind::Call ||
                    (expr.kind == Expression::Kind::SumAccess && !expr.nominal_sum_payload.empty())) {
                RegionMoveLowering forwarding = region_moves;
                forwarding.result_destination = result_destination;
                forwarding.result_region = result_region;
                return lower(expr, builder, i64, storage, field_storage, declarations, &forwarding);
            }
            if (expr.kind == Expression::Kind::Conditional) {
                llvm::Value* condition = expr.condition
                    ? lower(*expr.condition, builder, i64, storage, field_storage, declarations, &region_moves)
                    : builder.CreateZExt(builder.CreateICmpEQ(
                        lower(*expr.condition_lhs, builder, i64, storage, field_storage, declarations, &region_moves),
                        lower(*expr.condition_rhs, builder, i64, storage, field_storage, declarations, &region_moves)), i64);
                auto* yes = llvm::BasicBlock::Create(context, "owning.return.yes", function);
                auto* no = llvm::BasicBlock::Create(context, "owning.return.no", function);
                auto* join = llvm::BasicBlock::Create(context, "owning.return.join", function);
                builder.CreateCondBr(builder.CreateICmpNE(condition, llvm::ConstantInt::get(i64, 0)), yes, no);
                builder.SetInsertPoint(yes); auto* a = lower_return(*expr.when_true); auto* a_exit = builder.GetInsertBlock(); builder.CreateBr(join);
                builder.SetInsertPoint(no); auto* b = lower_return(*expr.when_false); auto* b_exit = builder.GetInsertBlock(); builder.CreateBr(join);
                builder.SetInsertPoint(join); auto* value = builder.CreatePHI(i64, 2);
                value->addIncoming(a, a_exit); value->addIncoming(b, b_exit); return value;
            }
            if (class_owns_arrays(fn.return_class) && (!array_region || !array_failure))
                throw std::runtime_error("owning return lacks local cleanup authority");
            const auto& cls = *record_classes.at(fn.return_class);
            auto* shape = class_types.at(fn.return_class);
            ConstructorValues parameters;
            ConstructorOwners constructor_sources;
            if (expr.kind == Expression::Kind::RecordConstruct) {
                collect_constructor(expr, cls, parameters, constructor_sources);
            } else if (expr.kind != Expression::Kind::Variable) {
                throw std::runtime_error("unsupported owning aggregate return expression");
            }
            const std::size_t count = std::count_if(cls.fields.begin(), cls.fields.end(), [](const ClassField& f) { return f.int_array; });
            auto* destinations = builder.CreateAlloca(loan_ptr, llvm::ConstantInt::get(i64, count));
            auto* sources = builder.CreateAlloca(loan_ptr, llvm::ConstantInt::get(i64, count));
            std::vector<llvm::Value*> shadows;
            std::size_t position = 0;
            for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                const auto& field = cls.fields[i];
                auto* destination = builder.CreateStructGEP(shape, result_destination, static_cast<unsigned>(i));
                if (field.int_array) {
                    std::string source_key;
                    llvm::Value* source_place = nullptr;
                    if (expr.kind == Expression::Kind::Variable) {
                        source_key = field_key(expr.name, field.name);
                        source_place = require_native_entry(field_storage, source_key, "owning return field storage");
                    } else {
                        source_key = require_native_entry(constructor_sources, field.name, "owning return constructor source");
                        source_place = owner_place(source_key);
                    }
                    auto* index = llvm::ConstantInt::get(i64, position++);
                    builder.CreateStore(destination, builder.CreateGEP(loan_ptr, destinations, index));
                    builder.CreateStore(source_place, builder.CreateGEP(loan_ptr, sources, index));
                    shadows.push_back(require_native_entry(array_failure_places, source_key, "owning return cleanup shadow"));
                } else {
                    auto* value = expr.kind == Expression::Kind::Variable
                        ? builder.CreateLoad(i64, field_storage.at(field_key(expr.name, field.name)))
                        : lower(*field.initializer_expression, builder, i64, parameters, no_fields, declarations, &region_moves);
                    builder.CreateStore(value, destination);
                }
            }
            if (count == 0) return llvm::ConstantInt::get(i64, 0);
            auto* status = builder.CreateCall(arrayTransferMany, {array_region, result_region,
                llvm::ConstantInt::get(i64, count), destinations, sources});
            auto* ok = llvm::BasicBlock::Create(context, "owning.return.transferred", function);
            auto* denied = llvm::BasicBlock::Create(context, "owning.return.denied", function);
            builder.CreateCondBr(builder.CreateICmpEQ(status, llvm::ConstantInt::get(status->getType(), 0)), ok, denied);
            builder.SetInsertPoint(denied); builder.CreateStore(status, array_failure_status); builder.CreateBr(array_failure);
            builder.SetInsertPoint(ok);
            for (auto* shadow : shadows) builder.CreateStore(llvm::ConstantInt::get(i64, 0), shadow);
            return llvm::ConstantInt::get(i64, 0); // owning ABI publishes through caller storage
        };
        // Branch-local trivial i64 owners are initialized only along their
        // reached predecessor and end their lifetime before the join. They
        // never enter the enclosing lexical_slots or deferred cleanup list.
        bool structured_returns = false;
        std::function<void(const Statement&)> find_returns = [&](const Statement& stmt) {
            if (stmt.kind == Statement::Kind::Return) structured_returns = true;
            for (const auto& child : stmt.then_statements) find_returns(child);
            for (const auto& child : stmt.else_statements) find_returns(child);
        };
        for (const auto& stmt : fn.statements) find_returns(stmt);
        llvm::BasicBlock* structured_cleanup = structured_returns
            ? llvm::BasicBlock::Create(context, "exit.cleanup", function) : nullptr;
        llvm::Value* structured_snapshot = structured_returns && !fn.returns_void
            ? builder.CreateAlloca(i64, nullptr, "return.snapshot.slot") : nullptr;
        struct ScopedSlot {
            std::string name;
            llvm::Value* address;
            std::size_t bytes;
            std::vector<std::string> fields;
            std::vector<std::string> subobjects;
            llvm::Value* array_shadow = nullptr;
            std::vector<std::string> owned_fields;
            llvm::Value* element_loan_token = nullptr;
            llvm::Value* element_loan_token_slot = nullptr;
            const ClassDecl* element_loan_class = nullptr;
            bool mutable_element_loan = false;
        };
        auto scoped_value = [&](const LocalBinding& local, llvm::Value* init, llvm::Value* borrowed_array_region = nullptr) {
            const bool record = !local.class_name.empty();
            const bool owned_record = record && (local.move_class || (!local.projected_array_loan &&
                !local.array_iteration_loan && class_owns_result(local.class_name)));
            llvm::Type* shape = record ? static_cast<llvm::Type*>(class_types.at(local.class_name)) : i64;
            const std::size_t bytes = record ? record_classes.at(local.class_name)->fields.size() * 8 : 8;
            // Allocate once per native invocation, never on every back-edge.
            llvm::IRBuilder<> entry_slots(&function->getEntryBlock(), function->getEntryBlock().begin());
            auto* slot = entry_slots.CreateAlloca(shape, nullptr, local.name + ".arm.stack");
            if (local.int_array) entry_slots.CreateStore(llvm::ConstantInt::get(i64, 0), slot);
            // Array handle slots remain addressable for the whole invocation:
            // a common return epilogue may inspect an unreached declaration.
            // The resource itself is still created/dropped at lexical edges.
            if (!local.int_array && !local.explicit_factory_take &&
                    !(owned_record && class_owns_arrays(local.class_name)))
                native_lifetime_start(builder, slot, bytes);
            ScopedSlot result{local.name, slot, bytes, {}, {}, nullptr, {}};
            if (local.explicit_factory_take || (owned_record && class_owns_arrays(local.class_name))) {
                // Entry-dominating, zero-initialized field and cleanup slots:
                // an earlier return must see no owned handles for a declaration
                // it did not reach. Keep the backing stack storage live for
                // the whole invocation; acquire resources only at this point.
                const auto& cls = *record_classes.at(local.class_name);
                const bool arrays = class_owns_arrays(local.class_name);
                if ((arrays && (!array_region || !array_handle_shadows)) || !local.initializer ||
                        !class_owns_result(local.class_name))
                    throw std::runtime_error("E_ORDERED_OWNER_PROFILE: missing owning result ABI");
                // Publish field mappings only after evaluating the factory call.
                std::vector<std::pair<std::string, llvm::Value*>> staged;
                llvm::IRBuilder<> shadow_slots(arrays
                    ? llvm::cast<llvm::Instruction>(array_handle_shadows)->getNextNode() : slot);
                for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                    const auto& field = cls.fields[i];
                    const auto key = field_key(local.name, field.name);
                    auto* address = entry_slots.CreateStructGEP(class_types.at(local.class_name), slot,
                        static_cast<unsigned>(i), key + ".ordered.field");
                    entry_slots.CreateStore(llvm::ConstantInt::get(i64, 0), address);
                    staged.emplace_back(key, address);
                    result.fields.push_back(key);
                    if (field.int_array) {
                        if (next_array_shadow >= array_owner_count)
                            throw std::runtime_error("missing ordered owning result cleanup slot");
                        auto* shadow = shadow_slots.CreateGEP(i64, array_handle_shadows,
                            llvm::ConstantInt::get(i64, next_array_shadow++), key + ".ordered.shadow");
                        if (!array_failure_places.emplace(key, shadow).second)
                            throw std::runtime_error("duplicate ordered owner shadow");
                        result.owned_fields.push_back(key);
                    }
                }
                RegionMoveLowering call_moves = region_moves;
                call_moves.result_destination = slot;
                call_moves.result_region = array_region;
                lower(*local.initializer, builder, i64, storage, field_storage, declarations, &call_moves);
                for (const auto& field : staged) {
                    if (!field_storage.emplace(field.first, field.second).second)
                        throw std::runtime_error("ordered owner field collision");
                }
                for (const auto& key : result.owned_fields) {
                    builder.CreateStore(builder.CreateLoad(i64, field_storage.at(key)), array_failure_places.at(key));
                    array_field_keys.insert(key);
                }
                if (!storage.emplace(local.name, slot).second ||
                        (arrays && !class_array_regions.emplace(local.name, array_region).second))
                    throw std::runtime_error("ordered owner storage collision");
                result.subobjects = register_subobjects(local.name, local.class_name, slot);
                return result;
            }
            if (local.int_array) {
                llvm::Value* split_source = nullptr;
                llvm::Value* split_delimiter = nullptr;
                if (local.initializer) {
                    const auto& split = *local.initializer;
                    if (split.kind != Expression::Kind::ArrayCall ||
                            split.name != "split_literal" || !split.left ||
                            split.arguments.size() != 1 ||
                            local.array_element_type != ScalarType::String)
                        throw std::runtime_error("unchecked scoped String.split_literal owner");
                    split_source = lower(*split.left, builder, i64,
                        storage, field_storage, declarations, &region_moves);
                    split_delimiter = lower(*split.arguments.front(), builder, i64,
                        storage, field_storage, declarations, &region_moves);
                }
                init = new_checked_array(local.name);
                result.array_shadow = require_native_entry(array_failure_places, local.name, "scoped array cleanup shadow");
                array_names.insert(local.name);
                if (local.initializer) {
                    if (!array_region || !array_failure || !array_failure_status)
                        throw std::runtime_error("scoped String.split_literal lacks array region");
                    auto split_call = module.getOrInsertFunction("ores_string_split_literal",
                        llvm::FunctionType::get(llvm::Type::getInt32Ty(context),
                            {native_ptr, i64, i64, i64}, false));
                    auto* status = builder.CreateCall(split_call,
                        {array_region, init, split_source, split_delimiter},
                        local.name + ".scoped.split.status");
                    auto* ok = llvm::BasicBlock::Create(
                        context, local.name + ".scoped.split.ok", function);
                    auto* denied = llvm::BasicBlock::Create(
                        context, local.name + ".scoped.split.denied", function);
                    builder.CreateCondBr(builder.CreateICmpEQ(status,
                        llvm::ConstantInt::get(status->getType(), 0)), ok, denied);
                    builder.SetInsertPoint(denied);
                    builder.CreateStore(status, array_failure_status);
                    builder.CreateBr(array_failure);
                    builder.SetInsertPoint(ok);
                }
            }
            if (record) {
                const auto& cls = *record_classes.at(local.class_name);
                llvm::Value* schema = nullptr;
                if (local.array_iteration_loan) {
                    if (!borrowed_array_region || !init)
                        throw std::runtime_error("readonly for-of element lacks array region authority");
                    result.element_loan_token = init;
                    result.element_loan_class = &cls;
                    if (class_owns_arrays(local.class_name)) {
                        class_array_regions.emplace(local.name, borrowed_array_region);
                        for (const auto& field : cls.fields)
                            if (field.int_array) array_field_keys.insert(field_key(local.name, field.name));
                    }
                }
                if (local.projected_array_loan) {
                    const auto& projection = *local.initializer->left;
                    init = lower(projection, builder, i64, storage, field_storage, declarations, &region_moves);
                    result.element_loan_token = init;
                    result.element_loan_token_slot = entry_slots.CreateAlloca(i64, nullptr, local.name + ".loan.live.token");
                    entry_slots.CreateStore(llvm::ConstantInt::get(i64, 0), result.element_loan_token_slot);
                    builder.CreateStore(init, result.element_loan_token_slot);
                    result.element_loan_class = &cls;
                    result.mutable_element_loan = local.owner_mutable;
                    if (class_owns_arrays(local.class_name)) {
                        class_array_regions.emplace(local.name, receiver_array_region(*projection.left, &region_moves));
                        for (const auto& field : cls.fields)
                            if (field.int_array) array_field_keys.insert(field_key(local.name, field.name));
                    }
                }
                if (owned_record) {
                    if (class_owns_arrays(local.class_name) || (!local.initializer && !local.move_class))
                        throw std::runtime_error("unchecked scoped owned class factory");
                    if (local.move_class) {
                        // The class owns no arrays, so nothing has to be
                        // disarmed in the source: its slot just ends unused.
                        for (std::size_t i = 0; i < cls.fields.size(); ++i)
                            builder.CreateStore(builder.CreateLoad(i64,
                                    field_storage.at(field_key(local.move_source, cls.fields[i].name)),
                                    local.move_source + "." + cls.fields[i].name + ".take"),
                                builder.CreateStructGEP(class_types.at(local.class_name), slot,
                                    static_cast<unsigned>(i)));
                    } else if (local.initializer->kind == Expression::Kind::RecordConstruct) {
                        ConstructorValues values;
                        ConstructorOwners owners;
                        collect_constructor(*local.initializer, cls, values, owners);
                        for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                            auto* address = builder.CreateStructGEP(class_types.at(local.class_name), slot,
                                static_cast<unsigned>(i));
                            auto* value = lower(*cls.fields[i].initializer_expression, builder, i64,
                                values, no_fields, declarations, &region_moves);
                            builder.CreateStore(value, address);
                        }
                    } else {
                        RegionMoveLowering call_moves = region_moves;
                        call_moves.result_destination = slot;
                        call_moves.result_region = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(native_ptr));
                        lower(*local.initializer, builder, i64, storage, field_storage, declarations, &call_moves);
                    }
                } else {
                    schema = llvm::ConstantInt::get(i64, record_schemas.at(cls.name));
                    builder.CreateCall(record_check, {init, schema});
                }
                for (std::size_t i = 0; i < cls.fields.size(); ++i) {
                    auto* address = builder.CreateStructGEP(class_types.at(local.class_name), slot, static_cast<unsigned>(i));
                    if (!owned_record) {
                        auto* value = builder.CreateCall(record_get, {init, schema, llvm::ConstantInt::get(i64, i)});
                        builder.CreateStore(value, address);
                    }
                    const auto key = field_key(local.name, cls.fields[i].name);
                    if (!field_storage.emplace(key, address).second) throw std::runtime_error("scoped record field collision");
                    result.fields.push_back(key);
                }
            } else builder.CreateStore(init, slot);
            if (!storage.emplace(local.name, slot).second) throw std::runtime_error("scoped value shadows existing storage");
            if (record) result.subobjects = register_subobjects(local.name, local.class_name, slot);
            return result;
        };
        auto finish_scope = [&](const ScopedSlot& slot) {
            if (slot.element_loan_token_slot) {
                auto* token = builder.CreateLoad(i64, slot.element_loan_token_slot);
                auto* live = llvm::BasicBlock::Create(context, "element.loan.finish.live", function);
                auto* retired = llvm::BasicBlock::Create(context, "element.loan.finish.retired", function);
                builder.CreateCondBr(builder.CreateICmpNE(token, llvm::ConstantInt::get(i64, 0)), live, retired);
                builder.SetInsertPoint(live);
                if (slot.mutable_element_loan) {
                    const auto& cls = *slot.element_loan_class;
                    auto write_field = module.getOrInsertFunction("ores_record_set",
                        llvm::FunctionType::get(i64, {i64,i64,i64,i64}, false));
                    auto* schema = llvm::ConstantInt::get(i64, record_schemas.at(cls.name));
                    for (std::size_t k = 0; k < cls.fields.size(); ++k) {
                        const auto& field = cls.fields[k];
                        if (field.final_field || field.int_array) continue;
                        auto* value = builder.CreateLoad(i64, field_storage.at(field_key(slot.name, field.name)));
                        builder.CreateCall(write_field, {token, schema, llvm::ConstantInt::get(i64, k), value});
                    }
                }
                builder.CreateStore(llvm::ConstantInt::get(i64, 0), slot.element_loan_token_slot);
                native_lifetime_end(builder, slot.address, slot.bytes);
                builder.CreateBr(retired);
                builder.SetInsertPoint(retired);
                return;
            }
            if (!slot.owned_fields.empty()) {
                for (auto it = slot.owned_fields.rbegin(); it != slot.owned_fields.rend(); ++it) {
                    auto* address = field_storage.at(*it);
                    auto* handle = builder.CreateLoad(i64, address);
                    auto* drop = llvm::BasicBlock::Create(context, "ordered.owner.drop", function);
                    auto* next = llvm::BasicBlock::Create(context, "ordered.owner.drop.next", function);
                    builder.CreateCondBr(builder.CreateICmpNE(handle, llvm::ConstantInt::get(i64, 0)), drop, next);
                    builder.SetInsertPoint(drop);
                    builder.CreateCall(arrayDrop, {array_region, handle});
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0), address);
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0), array_failure_places.at(*it));
                    builder.CreateBr(next);
                    builder.SetInsertPoint(next);
                }
                return;
            }
            if (slot.array_shadow) {
                // The cleanup shadow outlives lexical storage and is also
                // consumed by the resource-failure epilogue. Retire both
                // slots before the next loop iteration can allocate again.
                auto* handle = builder.CreateLoad(i64, slot.address);
                auto* drop = llvm::BasicBlock::Create(context, "scope.array.drop", function);
                auto* next = llvm::BasicBlock::Create(context, "scope.array.drop.next", function);
                builder.CreateCondBr(builder.CreateICmpNE(handle, llvm::ConstantInt::get(i64, 0)), drop, next);
                builder.SetInsertPoint(drop);
                builder.CreateCall(arrayDrop, {array_region, handle});
                builder.CreateStore(llvm::ConstantInt::get(i64, 0), slot.address);
                builder.CreateStore(llvm::ConstantInt::get(i64, 0), slot.array_shadow);
                builder.CreateBr(next);
                builder.SetInsertPoint(next);
            }
            if (!slot.array_shadow) native_lifetime_end(builder, slot.address, slot.bytes);
        };
        auto forget_array_scope = [&](const ScopedSlot& slot) {
            if (slot.array_shadow) {
                array_names.erase(slot.name);
                array_failure_places.erase(slot.name);
            }
            if (slot.element_loan_token) {
                class_array_regions.erase(slot.name);
                for (const auto& key : slot.fields) array_field_keys.erase(key);
            }
            if (!slot.owned_fields.empty()) {
                class_array_regions.erase(slot.name);
                for (const auto& key : slot.owned_fields) {
                    array_field_keys.erase(key);
                    array_failure_places.erase(key);
                }
            }
        };
        auto end_scope = [&](const ScopedSlot& slot) {
            finish_scope(slot);
            forget_array_scope(slot);
            for (const auto& key : slot.subobjects) { storage.erase(key); class_array_regions.erase(key); }
            for (const auto& key : slot.fields) field_storage.erase(key);
            storage.erase(slot.name);
        };
        std::vector<ScopedSlot> active_scopes;
        // Compiler-owned opaque span tokens: not visible to guest expressions.
        // This stack represents only the non-suspending region being lowered.
        std::vector<llvm::Value*> active_telemetry_scopes;
        std::vector<ScopedSlot> ordered_root_scopes;
        auto forget_scope = [&](const ScopedSlot& slot) {
            forget_array_scope(slot);
            for (const auto& key : slot.subobjects) { storage.erase(key); class_array_regions.erase(key); }
            for (const auto& key : slot.fields) field_storage.erase(key);
            storage.erase(slot.name);
        };
        std::function<void(const std::vector<Statement>&)> lower_arm;
        std::function<void(const Statement&)> lower_control;
        // Only lexical, synchronous loop edges are admitted. A break or
        // continue leaves every scope and span opened since the loop body began.
        struct LoopTargets {
            llvm::BasicBlock* next;
            llvm::BasicBlock* leave;
            std::size_t scopes;
            std::size_t spans;
        };
        std::vector<LoopTargets> loop_targets;
        auto lower_loop_body = [&](const std::vector<Statement>& body, llvm::BasicBlock* next,
                llvm::BasicBlock* leave, std::size_t scopes) {
            loop_targets.push_back({next, leave, scopes, active_telemetry_scopes.size()});
            lower_arm(body);
            loop_targets.pop_back();
        };
        lower_arm = [&](const std::vector<Statement>& arm) {
            const auto scope_start = active_scopes.size();
            std::vector<std::string> class_loans;
            for (const auto& action : arm) {
                if (native_block_has_terminator(builder.GetInsertBlock())) {
                    probes.unreached(arm, action);
                    break;
                }
                cover(action.coverage_site);
                if (action.kind == Statement::Kind::ForEach || action.kind == Statement::Kind::ForIndex || action.kind == Statement::Kind::Conditional || action.kind == Statement::Kind::Return || action.kind == Statement::Kind::UsingTelemetrySpan || action.kind == Statement::Kind::Loop || action.kind == Statement::Kind::Break || action.kind == Statement::Kind::Continue || action.kind == Statement::Kind::Throw) {
                    lower_control(action); continue;
                }
                if (action.kind != Statement::Kind::ScopedLocal) {
                    lower_effect(action);
                    continue;
                }
                const LocalBinding& local = *action.branch_local;
                if (local.named_class_loan) {
                    alias_class(local);
                    class_loans.push_back(local.name);
                    continue;
                }
                llvm::Value* init = (local.initializer && !local.int_array && !local.projected_array_loan && !class_owns_result(local.class_name))
                    ? lower(*local.initializer, builder, i64,
                        storage, field_storage, declarations, &region_moves) : nullptr;
                active_scopes.push_back(scoped_value(local, init));
            }
            while (active_scopes.size() > scope_start) {
                const auto scope = active_scopes.back(); active_scopes.pop_back();
                if (!native_block_has_terminator(builder.GetInsertBlock())) end_scope(scope);
                else forget_scope(scope);
            }
            for (const auto& loan : class_loans) forget_class_alias(loan);
        };
        lower_control = [&](const Statement& stmt) {
            if (stmt.kind == Statement::Kind::Throw) {
                auto* text = stmt.expression ? lower(*stmt.expression, builder, i64, storage,
                    field_storage, declarations, &region_moves) : nullptr;
                pending_cleanup_v1::fail_throw(builder, stmt.throw_message, text);
                return;
            }
            if (stmt.kind == Statement::Kind::Break ||
                    stmt.kind == Statement::Kind::Continue) {
                if (loop_targets.empty())
                    throw std::runtime_error("native break/continue has no lexical loop");
                const LoopTargets target = loop_targets.back();
                for (auto i = active_telemetry_scopes.size(); i > target.spans; --i)
                    builder.CreateCall(telemetryEnd, {active_telemetry_scopes[i - 1]});
                for (auto i = active_scopes.size(); i > target.scopes; --i)
                    finish_scope(active_scopes[i - 1]);
                builder.CreateBr(stmt.kind == Statement::Kind::Break ? target.leave : target.next);
                return;
            }
            if (stmt.kind == Statement::Kind::Loop) {
                auto* header = llvm::BasicBlock::Create(context, "scalar.loop.header", function);
                auto* body = llvm::BasicBlock::Create(context, "scalar.loop.body", function);
                auto* exit = llvm::BasicBlock::Create(context, "scalar.loop.exit", function);
                builder.CreateBr(header);
                builder.SetInsertPoint(header);
                builder.CreateBr(body);
                builder.SetInsertPoint(body);
                lower_loop_body(stmt.then_statements, header, exit, active_scopes.size());
                if (!native_block_has_terminator(builder.GetInsertBlock()))
                    builder.CreateBr(header);
                builder.SetInsertPoint(exit);
                return;
            }
            if (stmt.kind == Statement::Kind::UsingTelemetrySpan) {
                if (!has_native_telemetry || !telemetryBegin.getCallee()
                        || !telemetryEnd.getCallee())
                    throw std::runtime_error("LLVM native telemetry ABI missing");
                llvm::Value* name = native_global_string_ptr(builder, 
                    stmt.telemetry_operation, "atto.telemetry.operation");
                llvm::Value* token = builder.CreateCall(
                    telemetryBegin,
                    {name, llvm::ConstantInt::get(i64, stmt.telemetry_operation.size())},
                    "atto.telemetry.scope.token");
                active_telemetry_scopes.push_back(token);
                lower_arm(stmt.then_statements);
                active_telemetry_scopes.pop_back();
                if (!native_block_has_terminator(builder.GetInsertBlock()))
                    builder.CreateCall(telemetryEnd, {token});
                return;
            }
            if (stmt.kind == Statement::Kind::Return) {
                auto* result = stmt.expression ? lower_return(*stmt.expression) : nullptr;
                if (!fn.returns_void) builder.CreateStore(result, structured_snapshot);
                // End only the live lexical span stack, LIFO, before dropping
                // temporary owners and taking the structured cleanup edge.
                for (auto it = active_telemetry_scopes.rbegin();
                     it != active_telemetry_scopes.rend(); ++it)
                    builder.CreateCall(telemetryEnd, {*it});
                for (auto it = active_scopes.rbegin(); it != active_scopes.rend(); ++it)
                    finish_scope(*it);
                builder.CreateBr(structured_cleanup); return;
            }
            if (stmt.kind == Statement::Kind::ForIndex) {
                cover(stmt.branch_local->coverage_site);
                auto* initial = lower(*stmt.branch_local->initializer, builder, i64, storage, field_storage, declarations, &region_moves);
                const auto counter = scoped_value(*stmt.branch_local, initial); active_scopes.push_back(counter);
                auto* header = llvm::BasicBlock::Create(context, "for.index.header", function);
                auto* body = llvm::BasicBlock::Create(context, "for.index.body", function);
                auto* step = llvm::BasicBlock::Create(context, "for.index.step", function);
                auto* exit = llvm::BasicBlock::Create(context, "for.index.exit", function);
                builder.CreateBr(header); builder.SetInsertPoint(header);
                auto* condition = lower(*stmt.condition, builder, i64, storage, field_storage, declarations, &region_moves);
                builder.CreateCondBr(builder.CreateICmpNE(condition, llvm::ConstantInt::get(i64, 0)), body, exit);
                builder.SetInsertPoint(body);
                lower_loop_body(stmt.then_statements, step, exit, active_scopes.size());
                if (!native_block_has_terminator(builder.GetInsertBlock())) builder.CreateBr(step);
                if (llvm::pred_empty(step)) {
                    step->eraseFromParent();
                    probes.unreached(stmt.coverage_else);
                } else {
                    builder.SetInsertPoint(step);
                    cover(stmt.coverage_else);
                    auto* next = lower(*stmt.loop_step, builder, i64, storage, field_storage, declarations, &region_moves);
                    builder.CreateStore(next, counter.address); builder.CreateBr(header);
                }
                active_scopes.pop_back(); builder.SetInsertPoint(exit); end_scope(counter); return;
            }
            if (stmt.kind == Statement::Kind::ForEach) {
                auto* selected = receiver_array_region(*stmt.expression, &region_moves);
                auto* handle = builder.CreateLoad(i64, array_handle_address(*stmt.expression, storage, field_storage, &region_moves));
                auto* length = builder.CreateCall(arrayLength, {selected, handle});
                auto* entrance = builder.GetInsertBlock();
                auto* header = llvm::BasicBlock::Create(context, "foreach.header", function);
                auto* body = llvm::BasicBlock::Create(context, "foreach.body", function);
                auto* step = llvm::BasicBlock::Create(context, "foreach.step", function);
                auto* exit = llvm::BasicBlock::Create(context, "foreach.exit", function);
                builder.CreateBr(header); builder.SetInsertPoint(header);
                auto* index = builder.CreatePHI(i64, 2, "foreach.index");
                index->addIncoming(llvm::ConstantInt::get(i64, 0), entrance);
                builder.CreateCondBr(builder.CreateICmpULT(index, length), body, exit);
                builder.SetInsertPoint(body);
                auto* element = builder.CreateCall(arrayGet, {selected, handle, index});
                if (!stmt.branch_local->class_name.empty()) record_facts.handles.insert(element);
                // The element belongs to the iteration, so break/continue end it too.
                const auto outer_scopes = active_scopes.size();
                auto scope = scoped_value(*stmt.branch_local, element, selected); active_scopes.push_back(scope);
                lower_loop_body(stmt.then_statements, step, exit, outer_scopes); active_scopes.pop_back();
                if (!native_block_has_terminator(builder.GetInsertBlock())) {
                    end_scope(scope); builder.CreateBr(step);
                } else forget_scope(scope);
                if (llvm::pred_empty(step)) step->eraseFromParent();
                else {
                    builder.SetInsertPoint(step);
                    auto* next = builder.CreateAdd(index, llvm::ConstantInt::get(i64, 1));
                    auto* tail = builder.GetInsertBlock(); builder.CreateBr(header); index->addIncoming(next, tail);
                }
                builder.SetInsertPoint(exit); return;
            }
            llvm::Value* condition = nullptr;
            if (stmt.condition) condition = lower(*stmt.condition, builder, i64, storage, field_storage, declarations, &region_moves);
            else {
                auto* a = lower(*stmt.condition_lhs, builder, i64, storage, field_storage, declarations, &region_moves);
                auto* b = lower(*stmt.condition_rhs, builder, i64, storage, field_storage, declarations, &region_moves);
                condition = builder.CreateZExt(builder.CreateICmpEQ(a, b), i64);
            }
            auto* yes = llvm::BasicBlock::Create(context, "if.then", function);
            auto* no = llvm::BasicBlock::Create(context, "if.else", function);
            auto* join = llvm::BasicBlock::Create(context, "if.merge", function);
            builder.CreateCondBr(builder.CreateICmpNE(condition, llvm::ConstantInt::get(i64, 0)), yes, no);
            builder.SetInsertPoint(yes); cover(stmt.coverage_then); lower_arm(stmt.then_statements); const bool yes_live = !native_block_has_terminator(builder.GetInsertBlock()); if (yes_live) builder.CreateBr(join);
            builder.SetInsertPoint(no); cover(stmt.coverage_else); lower_arm(stmt.else_statements); const bool no_live = !native_block_has_terminator(builder.GetInsertBlock()); if (no_live) builder.CreateBr(join);
            builder.SetInsertPoint(join); if (!yes_live && !no_live) builder.CreateUnreachable();
        };
        if (fn.caught_throw_value) {
            // Real native CFG edges. Evaluate payload once, run scoped LIFO
            // cleanups, and transfer the typed scalar into the catch binding.
            llvm::Value* thrown = lower(*fn.caught_throw_value, builder, i64,
                storage, field_storage, declarations, &region_moves);
            llvm::Value* caught = builder.CreateAlloca(i64, nullptr, "catch.i64.slot");
            builder.CreateStore(thrown, caught);
            llvm::BasicBlock* unwind = llvm::BasicBlock::Create(
                context, "throw.cleanup", function);
            llvm::BasicBlock* handler = llvm::BasicBlock::Create(
                context, "throw.catch", function);
            builder.CreateBr(unwind);
            builder.SetInsertPoint(unwind);
            for (auto it = fn.caught_throw_defers.rbegin();
                 it != fn.caught_throw_defers.rend(); ++it) {
                llvm::Value* updated = lower(*it->expression, builder, i64,
                    storage, field_storage, declarations, &region_moves);
                builder.CreateStore(updated, field_storage.at(
                    field_key(it->receiver, it->field)));
            }
            builder.CreateBr(handler);
            builder.SetInsertPoint(handler);
            if (!storage.emplace(fn.catch_binding, caught).second)
                throw std::runtime_error("duplicate native caught throw binding");
        }
        for (const auto& stmt : fn.statements) {
            if (stmt.kind == Statement::Kind::Defer) {
                deferred_effects.push_back(&stmt);
                pending_cleanups.push_back(pending_cleanup_v1::link(builder,
                    !wasm32_target && !cortex_m_target,
                    [&](llvm::IRBuilder<>& at, llvm::Function& body) {
                        // Resource failure inside the cleanup is terminal: the
                        // frame's own status exit is not reachable from here.
                        auto* denied = llvm::BasicBlock::Create(context, "cleanup.failed", &body);
                        auto moves = region_moves;
                        if (moves.resource_failure) moves.resource_failure = denied;
                        if (moves.checked_failure) moves.checked_failure = denied;
                        lower_deferred(stmt, at, moves);
                        if (denied->use_empty()) { denied->eraseFromParent(); return; }
                        llvm::IRBuilder<> failed(denied);
                        pending_cleanup_v1::fail_operation(failed);
                    }));
                continue;
            }
            if (native_block_has_terminator(builder.GetInsertBlock())) {
                probes.unreached(fn.statements, stmt);
                break;
            }
            cover(stmt.coverage_site);
            if (stmt.kind == Statement::Kind::ScopedLocal) {
                const auto& local = *stmt.branch_local;
                if (local.named_class_loan) {
                    alias_class(local);
                    continue;
                }
                auto* value = (local.initializer && !local.int_array && !local.explicit_factory_take && !local.projected_array_loan && !class_owns_result(local.class_name))
                    ? lower(*local.initializer, builder, i64, storage, field_storage, declarations, &region_moves)
                    : nullptr;
                ordered_root_scopes.push_back(scoped_value(local, value));
                continue;
            }
            if (stmt.kind == Statement::Kind::ForEach || stmt.kind == Statement::Kind::ForIndex ||
                    stmt.kind == Statement::Kind::Conditional || stmt.kind == Statement::Kind::UsingTelemetrySpan ||
                    stmt.kind == Statement::Kind::Loop || stmt.kind == Statement::Kind::Throw) {
                lower_control(stmt); continue;
            }
            lower_effect(stmt);
        }
        // Every path threw. The exit code below still needs a block to go in.
        if (!structured_returns && native_block_has_terminator(builder.GetInsertBlock()))
            builder.SetInsertPoint(llvm::BasicBlock::Create(context, "after.throw", function));

        if (fn.bounded_actor_churn) {
            // First dynamic actor-CFG slice. Scope the opaque actor ref to
            // exactly one bounded iteration. Each sourceStop is a trusted,
            // synchronous stop+join physical-quiescence barrier, so the ref,
            // actor heap and scheduler group have been retired before the
            // next loop back-edge can admit another incarnation.
            if (wasm32_target || cortex_m_target || fn.name != "main" ||
                    !fn.actor_spawns.empty() || !fn.actor_actions.empty() ||
                    !fn.ready_await_actor.empty() || !fn.done_await_actor.empty())
                throw std::runtime_error(
                    "bounded actor churn requires a native trusted-main lifetime");
            const auto& loop = *fn.bounded_actor_churn;
            const auto a = std::find_if(source.actors.begin(), source.actors.end(),
                [&](const ActorDecl& entry) {
                    return entry.name == loop.worker.actor_type;
                });
            if (a == source.actors.end() || !sourceSpawn.getCallee() ||
                    !sourceWaitReadyBlocking.getCallee() || !sourceStop.getCallee())
                throw std::runtime_error(
                    "bounded actor churn missing verified source-actor runtime");
            llvm::Value* counter_slot = storage.at(loop.counter);
            auto* condition = llvm::BasicBlock::Create(
                context, "actor.churn.condition", function);
            auto* body = llvm::BasicBlock::Create(
                context, "actor.churn.scoped.body", function);
            auto* complete = llvm::BasicBlock::Create(
                context, "actor.churn.complete", function);
            builder.CreateBr(condition);
            builder.SetInsertPoint(condition);
            llvm::Value* current = builder.CreateLoad(
                i64, counter_slot, loop.counter + ".current");
            llvm::Value* active = builder.CreateICmpSLT(
                current, llvm::ConstantInt::getSigned(i64, loop.upper_bound));
            builder.CreateCondBr(active, body, complete);
            builder.SetInsertPoint(body);
            llvm::Value* ctor = builder.CreatePointerCast(
                actorInits.at(loop.worker.actor_type), native_ptr);
            llvm::Value* handler = builder.CreatePointerCast(
                actorHandlers.at(loop.worker.actor_type), native_ptr);
            llvm::Value* scoped_actor = builder.CreateCall(
                sourceSpawn,
                {ctor, handler, llvm::ConstantInt::get(
                    i64, a->fields.size() + a->on_message.locals.size())},
                loop.worker.name + ".scoped.actor.id");
            // Join the constructor's READY transition on trusted main.
            // A naked spawn(); stop() can cancel before construction and
            // would falsely count an uninitialized actor incarnation.
            // This is explicitly host-only blocking glue, never a carrier
            // suspension or the source ActorRef.get_ready() Future protocol.
            auto* readiness = builder.CreateCall(sourceWaitReadyBlocking, {scoped_actor});
            auto* ready = llvm::BasicBlock::Create(context, "actor.churn.ready", function);
            auto* rejected = llvm::BasicBlock::Create(context, "actor.churn.ready.denied", function);
            builder.CreateCondBr(builder.CreateICmpEQ(readiness,
                llvm::ConstantInt::get(i32, ORES_SOURCE_ACTOR_STARTUP_READY)), ready, rejected);
            builder.SetInsertPoint(rejected);
            // A failed READY cannot count as a successful iteration.
            auto panic = module.getOrInsertFunction("abort",
                llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false));
            builder.CreateCall(panic);
            builder.CreateUnreachable();
            builder.SetInsertPoint(ready);
            builder.CreateCall(sourceStop, {scoped_actor});
            llvm::Value* next = builder.CreateAdd(
                current, llvm::ConstantInt::get(i64, 1),
                loop.counter + ".checked.next");
            builder.CreateStore(next, counter_slot);
            builder.CreateBr(condition);
            builder.SetInsertPoint(complete);
        }

        /*
         * A lifecycle await splits trusted-main execution at one verified point.
         * get_ready resumes before stop; get_done requests stop first and resumes
         * only after the scheduler's physical terminal acknowledgement. Neither
         * path blocks an actor carrier.
         */
        llvm::Value* awaited_result = nullptr;
        if (!fn.ready_await_actor.empty()) {
            auto* continuation_type =
                llvm::FunctionType::get(i64, {i64}, false);
            auto* resume = llvm::Function::Create(
                continuation_type,
                llvm::Function::InternalLinkage,
                function->getName().str() + ".ready_continuation",
                module);
            auto* admitted =
                llvm::BasicBlock::Create(context, "admitted", resume);
            llvm::IRBuilder<> resumed(admitted);
            auto* resumed_actor = &*resume->arg_begin();
            resumed_actor->setName(fn.ready_await_actor);

            const std::unordered_map<std::string, llvm::Value*> no_storage;
            const std::unordered_map<std::string, llvm::Value*> no_fields;
            for (const auto& action : fn.actor_actions) {
                if (action.kind != ActorAction::Kind::Send) continue;
                const auto& send = fn.actor_sends.at(action.index);
                llvm::Value* payload = lower(
                    *send.payload,
                    resumed,
                    i64,
                    no_storage,
                    no_fields,
                    declarations,
                    nullptr);
                if (send.reference != fn.ready_await_actor)
                    throw std::runtime_error(
                        "await continuation references unexpected ActorRef");
                resumed.CreateCall(sourceSend, {resumed_actor, payload});
            }
            llvm::Value* continuation_result = lower(
                *fn.result,
                resumed,
                i64,
                no_storage,
                no_fields,
                declarations,
                nullptr);
            resumed.CreateRet(continuation_result);

            llvm::Value* continuation_ptr =
                builder.CreatePointerCast(resume, native_ptr);
            awaited_result = builder.CreateCall(
                sourceAwaitReady,
                {
                    actorRefs.at(fn.ready_await_actor),
                    continuation_ptr,
                    llvm::ConstantInt::get(
                        llvm::cast<llvm::IntegerType>(i64),
                        static_cast<std::uint64_t>(fn.ready_await_offset))
                },
                "future.await.result");

            for (const auto& action : fn.actor_actions) {
                if (action.kind == ActorAction::Kind::Stop || action.kind == ActorAction::Kind::GracefulStop)
                    builder.CreateCall(
                        action.kind == ActorAction::Kind::GracefulStop ? sourceGracefulStop : sourceStop,
                        {actorRefs.at(fn.actor_stops.at(action.index))});
            }
        } else if (!fn.done_await_actor.empty()) {
            /*
             * get_done is a terminal lifecycle await. All observable actor
             * effects occur before the boundary; stop itself is only a
             * nonblocking scheduler request. The trusted runtime waits for
             * physical quiescence and resumes this scalar continuation.
             */
            for (const auto& action : fn.actor_actions) {
                if (action.kind == ActorAction::Kind::Send) {
                    const auto& send = fn.actor_sends.at(action.index);
                    llvm::Value* payload = lower(
                        *send.payload,
                        builder,
                        i64,
                        storage,
                        field_storage,
                        declarations,
                        &region_moves);
                    builder.CreateCall(
                        sourceSend,
                        {actorRefs.at(send.reference), payload});
                } else {
                    if (action.kind == ActorAction::Kind::GracefulStop)
                        throw std::runtime_error("native graceful_stop with get_done requires verified continuation lowering");
                    const auto& stopped = fn.actor_stops.at(action.index);
                    if (stopped != fn.done_await_actor)
                        throw std::runtime_error(
                            "get_done continuation references unexpected ActorRef");
                    builder.CreateCall(
                        sourceRequestStop,
                        {actorRefs.at(stopped)});
                }
            }

            auto* continuation_type =
                llvm::FunctionType::get(i64, {i64}, false);
            auto* resume = llvm::Function::Create(
                continuation_type,
                llvm::Function::InternalLinkage,
                function->getName().str() + ".done_continuation",
                module);
            auto* admitted =
                llvm::BasicBlock::Create(context, "admitted", resume);
            llvm::IRBuilder<> resumed(admitted);
            auto* resumed_actor = &*resume->arg_begin();
            resumed_actor->setName(fn.done_await_actor);

            const std::unordered_map<std::string, llvm::Value*> no_storage;
            const std::unordered_map<std::string, llvm::Value*> no_fields;
            llvm::Value* continuation_result = lower(
                *fn.result,
                resumed,
                i64,
                no_storage,
                no_fields,
                declarations,
                nullptr);
            resumed.CreateRet(continuation_result);

            llvm::Value* continuation_ptr =
                builder.CreatePointerCast(resume, native_ptr);
            awaited_result = builder.CreateCall(
                sourceAwaitDone,
                {
                    actorRefs.at(fn.done_await_actor),
                    continuation_ptr,
                    llvm::ConstantInt::get(
                        llvm::cast<llvm::IntegerType>(i64),
                        static_cast<std::uint64_t>(fn.done_await_offset))
                },
                "future.await.done.result");
        } else {
            // Emit observable actor effects in source order, including
            // late construction after the earlier actor physically retires.
            for (const auto& action : fn.actor_actions) {
                if (action.kind == ActorAction::Kind::Spawn) {
                    emit_actor_spawn(fn.actor_spawns.at(action.index));
                } else if (action.kind == ActorAction::Kind::Send) {
                    const auto& send = fn.actor_sends.at(action.index);
                    llvm::Value* payload = lower(
                        *send.payload,
                        builder,
                        i64,
                        storage,
                        field_storage,
                        declarations,
                        &region_moves);
                    builder.CreateCall(
                        sourceSend,
                        {actorRefs.at(send.reference), payload});
                } else {
                    if (action.kind == ActorAction::Kind::GracefulStop)
                        throw std::runtime_error("native graceful_stop requires verified READY source path");
                    builder.CreateCall(
                        sourceStop,
                        {actorRefs.at(fn.actor_stops.at(action.index))});
                }
            }
        }
        // One cleanup authority for every guarded-return path. A function
        // with only its final return and no registered defer has exactly one
        // exit by construction, so preserve its direct ret IR contract.
        // That fast path still runs the same drop and lifetime cleanup.
        auto emit_lexical_cleanup = [&]() {
            // Root lexical locals can be referenced by deferred cleanup.
            // Their lifetimes end after defers, unlike branch temporaries.
            for (auto it = ordered_root_scopes.rbegin(); it != ordered_root_scopes.rend(); ++it)
                finish_scope(*it);
            for (auto it = lexical_slots.rbegin(); it != lexical_slots.rend(); ++it) {
                if (it->projection_token) {
                    if (it->mutable_projection) {
                        const auto& cls = *it->projection_class;
                        auto write_field = module.getOrInsertFunction("ores_record_set",
                            llvm::FunctionType::get(i64, {i64,i64,i64,i64}, false));
                        auto* schema = llvm::ConstantInt::get(i64, record_schemas.at(cls.name));
                        for (std::size_t k = 0; k < cls.fields.size(); ++k) {
                            const auto& field = cls.fields[k];
                            if (field.final_field || field.int_array) continue;
                            auto* value = builder.CreateLoad(i64, field_storage.at(field_key(it->name, field.name)));
                            builder.CreateCall(write_field, {it->projection_token, schema, llvm::ConstantInt::get(i64, k), value});
                        }
                    }
                    native_lifetime_end(builder, it->address, it->bytes);
                } else if (it->nominal_sum) {
                    auto* handle = builder.CreateLoad(i64, it->address, "nominal.sum.drop.handle");
                    auto* do_drop = llvm::BasicBlock::Create(context, "nominal.sum.drop.live", function);
                    auto* next = llvm::BasicBlock::Create(context, "nominal.sum.drop.next", function);
                    builder.CreateCondBr(builder.CreateICmpNE(handle, llvm::ConstantInt::get(i64, 0)), do_drop, next);
                    builder.SetInsertPoint(do_drop);
                    auto drop = module.getOrInsertFunction("ores_owned_sum_drop",
                        llvm::FunctionType::get(builder.getInt32Ty(), {i64,i64,i64,i64}, false));
                    const bool option = it->nominal_sum->kind == NativeSumType::Kind::Option;
                    builder.CreateCall(drop, {handle, llvm::ConstantInt::get(i64, record_schemas.at(it->nominal_sum->name)),
                        llvm::ConstantInt::get(i64, option ? 2 : 3), llvm::ConstantInt::get(i64, option ? 1 : 0)});
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0), it->address);
                    builder.CreateBr(next); builder.SetInsertPoint(next);
                    native_lifetime_end(builder, it->address, it->bytes);
                } else if (it->actor_region_object) {
                    auto* i32 = llvm::Type::getInt32Ty(context);
                    llvm::Value* offset = builder.CreateLoad(i32, it->address,
                        it->name + ".actor.region.drop.offset");
                    builder.CreateCall(actorRegionGuestDrop, {offset});
                    builder.CreateStore(llvm::ConstantInt::get(i32, 0), it->address);
                } else if (it->int_array) {
                    llvm::Value* handle = builder.CreateLoad(i64,
                        it->address, it->name + ".array.drop.handle");
                    // A lexical rt take disarms its previous owner slot.
                    // Reject duplicate drops of moved handles by skipping 0.
                    llvm::BasicBlock* do_drop = llvm::BasicBlock::Create(
                        context, it->name + ".array.drop.live", function);
                    llvm::BasicBlock* after_drop = llvm::BasicBlock::Create(
                        context, it->name + ".array.drop.next", function);
                    builder.CreateCondBr(builder.CreateICmpNE(handle,
                        llvm::ConstantInt::get(i64, 0)), do_drop, after_drop);
                    builder.SetInsertPoint(do_drop);
                    builder.CreateCall(arrayDrop, {array_region, handle});
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0), it->address);
                    builder.CreateBr(after_drop);
                    builder.SetInsertPoint(after_drop);
                } else if (it->heap_owned) {
                    llvm::Value* flag = owned_live_flags.at(it->name);
                    llvm::Value* live = builder.CreateLoad(builder.getInt1Ty(), flag,
                        it->name + ".drop.if.live");
                    llvm::BasicBlock* do_drop = llvm::BasicBlock::Create(
                        context, it->name + ".drop.yes", function);
                    llvm::BasicBlock* after_drop = llvm::BasicBlock::Create(
                        context, it->name + ".drop.next", function);
                    builder.CreateCondBr(live, do_drop, after_drop);
                    builder.SetInsertPoint(do_drop);
                    llvm::Value* handle = builder.CreateLoad(i64,
                        it->address, it->name + ".drop.handle");
                    builder.CreateCall(regionDrop, {region, handle});
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0), it->address);
                    builder.CreateStore(builder.getFalse(), flag);
                    builder.CreateBr(after_drop);
                    builder.SetInsertPoint(after_drop);
                } else {
                    // A class owns each array handle independently. Drop
                    // fields in reverse declaration order before ending the
                    // containing record lifetime (no aliases may escape).
                    for (auto fld = it->owned_array_fields.rbegin();
                         fld != it->owned_array_fields.rend(); ++fld) {
                        llvm::Value* address = field_storage.at(*fld);
                        llvm::Value* handle = builder.CreateLoad(i64, address,
                            *fld + ".drop.handle");
                        // Whole-class moves clear the source field to zero.
                        // Skip disarmed places, otherwise the trusted runtime
                        // correctly treats drop(0) as a fatal invalid handle.
                        llvm::BasicBlock* do_drop = llvm::BasicBlock::Create(
                            context, *fld + ".drop.live", function);
                        llvm::BasicBlock* after_drop = llvm::BasicBlock::Create(
                            context, *fld + ".drop.next", function);
                        builder.CreateCondBr(builder.CreateICmpNE(handle,
                            llvm::ConstantInt::get(i64, 0)), do_drop, after_drop);
                        builder.SetInsertPoint(do_drop);
                        builder.CreateCall(arrayDrop, {array_region, handle});
                        builder.CreateStore(llvm::ConstantInt::get(i64, 0), address);
                        builder.CreateBr(after_drop);
                        builder.SetInsertPoint(after_drop);
                    }
                    // llvm.lifetime.end is not a source-level destructor.
                    native_lifetime_end(builder, it->address, it->bytes);
                }
            }
            if (array_region != nullptr) builder.CreateCall(arrayClose, {array_region});
            if (region != nullptr) builder.CreateCall(regionClose, {region});
        };
        llvm::BasicBlock* ordinary_exit = nullptr;  // set only with pending cleanups
        if (fn.early_returns.empty() && deferred_effects.empty() && !structured_returns) {
            // Maintain stable native IR (ret i64 42, for example) for
            // functions without a multi-exit cleanup obligation.
            cover(fn.coverage_return);
            llvm::Value* result = awaited_result
                ? awaited_result
                : (fn.result
                    ? lower_return(*fn.result)
                    : (fn.returns_void ? nullptr : llvm::ConstantInt::get(i64, 0))); // unreachable: every path threw
            emit_lexical_cleanup();
            // A synchronous same-signature forwarding call can reuse the incoming
            // borrow argument register. Do not mark a call that can touch a new
            // caller-frame slot, must run cleanup, or crosses a different ABI.
            // 'tail' is a target-dependent optimization hint, not a musttail
            // guarantee; the original calling convention remains unchanged.
            if (!wasm32_target && !cortex_m_target && !bounded_allocator_provider &&
                !tenant_vm_guest && source.actors.empty() && !awaited_result &&
                !fn.returns_void && fn.result && fn.result->kind == Expression::Kind::Call &&
                !fn.parameters.empty() && fn.parameters.size() <= 6 &&
                function->arg_size() == fn.parameters.size() &&
                std::all_of(fn.parameters.begin(), fn.parameters.end(), [](const auto& p) {
                    return p.mode != Parameter::Mode::Value;
                }) &&
                function->size() == 1) {
                if (auto* call = llvm::dyn_cast_or_null<llvm::CallInst>(result)) {
                    auto* target = call->getCalledFunction();
                    if (target && target != function && !target->isIntrinsic() &&
                        call->getFunctionType() == function->getFunctionType() &&
                        call->getCallingConv() == function->getCallingConv() &&
                        call->getCallingConv() == target->getCallingConv() &&
                        call->arg_size() == function->arg_size() &&
                        !call->hasOperandBundles() && call == &function->getEntryBlock().back()) {
                        // Only positional identity. Reordering or duplicating
                        // an incoming reference may be a legal call, but is
                        // not this no-movement optimization. No ABI changes.
                        bool frame_free = true;
                        for (unsigned i = 0; i < call->arg_size(); ++i) {
                            if (!function->getArg(i)->getType()->isPointerTy() ||
                                call->getArgOperand(i) != function->getArg(i)) {
                                frame_free = false;
                                break;
                            }
                        }
                        for (const auto& instruction : function->getEntryBlock()) {
                            // Class setup may have emitted unused field addresses.
                            // No loads, stores, allocation, calls, checks or cleanup
                            // may precede the forwarding call in this initial slice.
                            if (&instruction != call &&
                                !probes.owns(instruction) &&
                                !(llvm::isa<llvm::GetElementPtrInst>(instruction) &&
                                  instruction.use_empty())) {
                                frame_free = false;
                                break;
                            }
                        }
                        if (frame_free) call->setTailCallKind(llvm::CallInst::TCK_Tail);
                    }
                }
            }
            if (fn.returns_void) builder.CreateRetVoid();
            else builder.CreateRet(result);
        } else {
            llvm::Value* return_snapshot = fn.returns_void
                ? nullptr : (structured_returns ? structured_snapshot : builder.CreateAlloca(i64, nullptr, "return.snapshot.slot"));
            llvm::BasicBlock* cleanup = structured_returns ? structured_cleanup : llvm::BasicBlock::Create(
                context, "exit.cleanup", function);
            auto branch_to_cleanup = [&](llvm::Value* value) {
                if (!fn.returns_void) builder.CreateStore(value, return_snapshot);
                builder.CreateBr(cleanup);
            };
            if (!native_block_has_terminator(builder.GetInsertBlock())) {
                for (const auto& guard : fn.early_returns) {
                    cover(guard.coverage_site);
                    llvm::Value* conditionValue = nullptr;
                    if (guard.condition) {
                        conditionValue = lower(*guard.condition, builder, i64, storage, field_storage,
                            declarations, &region_moves);
                    } else {
                        llvm::Value* left = lower(*guard.lhs, builder, i64, storage, field_storage,
                            declarations, &region_moves);
                        llvm::Value* right = lower(*guard.rhs, builder, i64, storage, field_storage,
                            declarations, &region_moves);
                        conditionValue = builder.CreateZExt(
                            builder.CreateICmpEQ(left, right, "return.guard.eq.i1"),
                            i64, "return.guard.eq");
                    }
                    // Native 'guard cond { return ...; }' is a fail arm:
                    // return if the checked bool condition is false.
                    // Historical 'if cond { return ...; } fi' remains true-arm.
                    llvm::Value* takenCondition = guard.return_on_false
                        ? builder.CreateICmpEQ(
                            conditionValue, llvm::ConstantInt::get(i64, 0),
                            "return.guard.fail.i1")
                        : builder.CreateICmpNE(
                            conditionValue, llvm::ConstantInt::get(i64, 0),
                            "return.guard.cond.i1");
                    llvm::BasicBlock* taken = llvm::BasicBlock::Create(context, "guard.return", function);
                    llvm::BasicBlock* next = llvm::BasicBlock::Create(context, "guard.next", function);
                    builder.CreateCondBr(takenCondition, taken, next);
                    builder.SetInsertPoint(taken);
                    cover(guard.coverage_then);
                    cover(guard.coverage_return);
                    llvm::Value* selected = lower_return(*guard.result);
                    branch_to_cleanup(selected);
                    builder.SetInsertPoint(next);
                    cover(guard.coverage_else);
                }
                cover(fn.coverage_return);
                llvm::Value* result = awaited_result
                    ? awaited_result
                    : (fn.result
                        ? lower_return(*fn.result)
                        : (fn.returns_void ? nullptr : llvm::ConstantInt::get(i64, 0))); // unreachable: every path threw
                branch_to_cleanup(result);
            } else {
                for (const auto& guard : fn.early_returns)
                    for (const auto site : {guard.coverage_site, guard.coverage_then,
                                            guard.coverage_return, guard.coverage_else})
                        probes.unreached(site);
                probes.unreached(fn.coverage_return);
            }
            builder.SetInsertPoint(cleanup);
            // Capture the return before deferred calls can mutate class fields.
            for (std::size_t k = deferred_effects.size(); k != 0; --k) {
                pending_cleanup_v1::unlink(builder, pending_cleanups.at(k - 1));
                lower_deferred(*deferred_effects[k - 1], builder, region_moves);
            }
            emit_lexical_cleanup();
            if (fn.returns_void) builder.CreateRetVoid();
            else builder.CreateRet(builder.CreateLoad(i64, return_snapshot, "return.snapshot"));
            if (!pending_cleanups.empty()) ordinary_exit = builder.GetInsertBlock();
        }
        if (array_failure) {
            builder.SetInsertPoint(array_failure);
            // The shadow owner slots contain 0 until the corresponding
            // checked new call succeeds; drop in reverse construction order.
            for (std::size_t k = array_owner_count; k != 0; --k) {
                llvm::Value* address = builder.CreateGEP(i64, array_handle_shadows,
                    llvm::ConstantInt::get(i64, k - 1), "array.failure.drop.slot");
                llvm::Value* handle = builder.CreateLoad(i64, address, "array.failure.handle");
                llvm::BasicBlock* drop = llvm::BasicBlock::Create(
                    context, "array.failure.drop", function);
                llvm::BasicBlock* next = llvm::BasicBlock::Create(
                    context, "array.failure.next", function);
                builder.CreateCondBr(builder.CreateICmpNE(handle,
                    llvm::ConstantInt::get(i64, 0)), drop, next);
                builder.SetInsertPoint(drop);
                builder.CreateCall(arrayDrop, {array_region, handle});
                builder.CreateStore(llvm::ConstantInt::get(i64, 0), address);
                builder.CreateBr(next);
                builder.SetInsertPoint(next);
            }
            if (array_region != nullptr) builder.CreateCall(arrayClose, {array_region});
            if (region != nullptr) {
                for (auto it = heap_failure_slots.rbegin();
                     it != heap_failure_slots.rend(); ++it) {
                    llvm::Value* handle = builder.CreateLoad(i64, *it,
                        "owned.failure.handle");
                    llvm::BasicBlock* drop = llvm::BasicBlock::Create(
                        context, "owned.failure.drop", function);
                    llvm::BasicBlock* next = llvm::BasicBlock::Create(
                        context, "owned.failure.next", function);
                    builder.CreateCondBr(builder.CreateICmpNE(handle,
                        llvm::ConstantInt::get(i64, 0)), drop, next);
                    builder.SetInsertPoint(drop);
                    builder.CreateCall(regionDrop, {region, handle});
                    builder.CreateStore(llvm::ConstantInt::get(i64, 0), *it);
                    builder.CreateBr(next);
                    builder.SetInsertPoint(next);
                }
                builder.CreateCall(regionClose, {region});
            }
            // Preserve the exact checked status through cleanup, refusing
            // unknown or success status tags before guest-level error lowering.
            // Both expected resource errors still terminate here: a typed
            // throw/Result continuation MUST NOT resume with dropped owners.
            llvm::Value* typed_status = builder.CreateLoad(
                llvm::Type::getInt32Ty(context), array_failure_status,
                "array.failure.typed.status");
            llvm::BasicBlock* quota_error = llvm::BasicBlock::Create(
                context, "array.failure.limit", function);
            llvm::BasicBlock* memory_error = llvm::BasicBlock::Create(
                context, "array.failure.no-memory", function);
            llvm::BasicBlock* invalid_status = llvm::BasicBlock::Create(
                context, "array.failure.invalid-status", function);
            auto* dispatch = builder.CreateSwitch(typed_status, invalid_status, 2);
            dispatch->addCase(llvm::ConstantInt::get(
                llvm::Type::getInt32Ty(context), 1), quota_error);
            dispatch->addCase(llvm::ConstantInt::get(
                llvm::Type::getInt32Ty(context), 2), memory_error);
            for (llvm::BasicBlock* failure : {quota_error, memory_error}) {
                builder.SetInsertPoint(failure);
                // After callee cleanup, propagate the internal failure
                // status to caller cleanup. This is not a usable guest value.
                if (status_return)
                    builder.CreateRet(builder.CreateZExt(typed_status, i64));
                else {
                    builder.CreateCall(arrayUnhandled, {typed_status});
                    builder.CreateUnreachable();
                }
            }
            builder.SetInsertPoint(invalid_status);
            builder.CreateCall(arrayAbort, {});
            builder.CreateUnreachable();
        }
        if (ordinary_exit) pending_cleanup_v1::restore_on_other_returns(*function, ordinary_exit);
        if (bounded_scalar_recursion) {
            llvm::IRBuilder<> failure(frame_failed);
            failure.CreateRet(llvm::ConstantInt::get(i64, 0));
            // Every accepted return releases exactly one logical frame.
            // The denied entry is excluded (it never incremented depth).
            // No cleanup/ownership path is admitted in this subset.
            for (auto& block : *function) {
                if (block.getName() == "atto.frame.denied") continue;
                // A generated block may remain unterminated until later
                // lowering; dyn_cast_or_null is safe on a null terminator.
                auto* ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
                    block.getTerminator());
                if (!ret) continue;
                llvm::IRBuilder<> unwind(ret);
                llvm::Value* current = unwind.CreateLoad(
                    i64, guest_frame_depth, "atto.frame.depth.release");
                // A malformed generated path must not wrap the thread-local
                // depth to UINT64_MAX and poison subsequent execution.
                llvm::Value* empty = unwind.CreateICmpEQ(
                    current, llvm::ConstantInt::get(i64, 0));
                llvm::Value* next = unwind.CreateSelect(empty,
                    llvm::ConstantInt::get(i64, 0),
                    unwind.CreateSub(current, llvm::ConstantInt::get(i64, 1)));
                unwind.CreateStore(next, guest_frame_depth);
                llvm::Value* flagged = unwind.CreateLoad(
                    unwind.getInt1Ty(), guest_frame_exhausted);
                unwind.CreateStore(unwind.CreateOr(flagged, empty),
                    guest_frame_exhausted);
            }
        }
    }


    // Native sync generator v1: caller-owned pinned frame [state,index].
    // No guest/native stack survives a pull and no tracing-GC object is
    // introduced. ABI status is 1=YIELD, 0=DONE, -1=invalid activation.
    if (!source.generators.empty() && (wasm32_target || cortex_m_target))
        throw std::runtime_error(
            "native generator v1 is not yet admitted for wasm32/Cortex-M targets");
    for (const auto& generator : source.generators) {
        const auto linkage = generator.exported
            ? llvm::Function::ExternalLinkage
            : llvm::Function::InternalLinkage;
        const std::string prefix = "oreslang_rt_gen_" + generator.name + "_";
        auto* init = llvm::Function::Create(
            llvm::FunctionType::get(i32, {loan_ptr}, false),
            linkage, prefix + "init", module);
        auto* next = llvm::Function::Create(
            llvm::FunctionType::get(i32, {loan_ptr, loan_ptr}, false),
            linkage, prefix + "next", module);
        auto* close = llvm::Function::Create(
            llvm::FunctionType::get(i32, {loan_ptr}, false),
            linkage, prefix + "close", module);
        auto* zero = llvm::ConstantInt::get(i64, 0);
        auto* active_state = llvm::ConstantInt::get(i64, 1);
        auto* done_state = llvm::ConstantInt::get(i64, 2);
        const auto return_i32 = [&](llvm::IRBuilder<>& b, int value) {
            b.CreateRet(llvm::ConstantInt::getSigned(i32, value));
        };

        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", init));
            auto* frame = init->getArg(0);
            auto* nonnull = llvm::BasicBlock::Create(context, "nonnull", init);
            auto* invalid = llvm::BasicBlock::Create(context, "invalid", init);
            b.CreateCondBr(
                b.CreateICmpNE(frame, llvm::ConstantPointerNull::get(
                    llvm::cast<llvm::PointerType>(loan_ptr))),
                nonnull, invalid);
            b.SetInsertPoint(invalid);
            return_i32(b, -1);
            b.SetInsertPoint(nonnull);
            auto* state = b.CreateLoad(i64, frame, "state");
            auto* fresh = llvm::BasicBlock::Create(context, "fresh", init);
            auto* active = llvm::BasicBlock::Create(context, "active", init);
            auto* done = llvm::BasicBlock::Create(context, "done", init);
            auto* invalid_state = llvm::BasicBlock::Create(context, "invalid.state", init);
            auto* state_switch = b.CreateSwitch(state, invalid_state, 3);
            state_switch->addCase(zero, fresh);
            state_switch->addCase(active_state, active);
            state_switch->addCase(done_state, done);
            b.SetInsertPoint(fresh);
            b.CreateStore(active_state, frame);
            b.CreateStore(zero, b.CreateInBoundsGEP(i64, frame,
                llvm::ConstantInt::get(i64, 1)));
            return_i32(b, 1);
            b.SetInsertPoint(active);
            auto* active_index_addr = b.CreateInBoundsGEP(
                i64, frame, llvm::ConstantInt::get(i64, 1));
            auto* active_index = b.CreateLoad(i64, active_index_addr, "active.index");
            auto* active_valid = llvm::BasicBlock::Create(context, "active.valid", init);
            auto* active_invalid = llvm::BasicBlock::Create(context, "active.invalid", init);
            b.CreateCondBr(
                b.CreateICmpULE(active_index,
                    llvm::ConstantInt::get(i64, generator.yields.size())),
                active_valid, active_invalid);
            b.SetInsertPoint(active_valid);
            return_i32(b, 0);
            b.SetInsertPoint(active_invalid);
            return_i32(b, -1);
            b.SetInsertPoint(done);
            auto* done_index_addr = b.CreateInBoundsGEP(
                i64, frame, llvm::ConstantInt::get(i64, 1));
            auto* done_index = b.CreateLoad(i64, done_index_addr, "done.index");
            auto* done_valid = llvm::BasicBlock::Create(context, "done.valid", init);
            auto* done_invalid = llvm::BasicBlock::Create(context, "done.invalid", init);
            b.CreateCondBr(b.CreateICmpEQ(done_index, zero), done_valid, done_invalid);
            b.SetInsertPoint(done_valid);
            return_i32(b, 0);
            b.SetInsertPoint(done_invalid);
            return_i32(b, -1);
            b.SetInsertPoint(invalid_state);
            return_i32(b, -1);
        }

        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", next));
            auto args = next->arg_begin();
            auto* frame = &*args++;
            auto* out = &*args;
            auto* nonnull = llvm::BasicBlock::Create(context, "nonnull", next);
            auto* null_invalid = llvm::BasicBlock::Create(context, "null.invalid", next);
            auto* null_pointer = llvm::ConstantPointerNull::get(
                llvm::cast<llvm::PointerType>(loan_ptr));
            b.CreateCondBr(
                b.CreateAnd(b.CreateICmpNE(frame, null_pointer),
                            b.CreateICmpNE(out, null_pointer)),
                nonnull, null_invalid);
            b.SetInsertPoint(null_invalid);
            return_i32(b, -1);
            b.SetInsertPoint(nonnull);
            // The next() ABI writes a value through 'out' and advances the
            // two-word frame. Disallow output aliasing either frame slot:
            // otherwise out=frame could forge state and out=frame+1 could
            // overwrite the just-updated index (violating single delivery).
            auto* frame_index_addr = b.CreateInBoundsGEP(
                i64, frame, llvm::ConstantInt::get(i64, 1));
            auto* output_disjoint = b.CreateAnd(
                b.CreateICmpNE(out, frame),
                b.CreateICmpNE(out, frame_index_addr));
            auto* alias_invalid = llvm::BasicBlock::Create(
                context, "frame.output.alias", next);
            auto* alias_valid = llvm::BasicBlock::Create(
                context, "frame.output.disjoint", next);
            b.CreateCondBr(output_disjoint, alias_valid, alias_invalid);
            b.SetInsertPoint(alias_invalid);
            return_i32(b, -1);
            b.SetInsertPoint(alias_valid);
            auto* state = b.CreateLoad(i64, frame, "state");
            auto* active = llvm::BasicBlock::Create(context, "active", next);
            auto* done = llvm::BasicBlock::Create(context, "done", next);
            auto* invalid = llvm::BasicBlock::Create(context, "invalid", next);
            auto* state_switch = b.CreateSwitch(state, invalid, 2);
            state_switch->addCase(active_state, active);
            state_switch->addCase(done_state, done);
            b.SetInsertPoint(done);
            auto* done_index_addr = b.CreateInBoundsGEP(
                i64, frame, llvm::ConstantInt::get(i64, 1));
            auto* done_index = b.CreateLoad(i64, done_index_addr, "done.index");
            auto* done_valid = llvm::BasicBlock::Create(context, "done.valid", next);
            auto* done_invalid = llvm::BasicBlock::Create(context, "done.invalid", next);
            b.CreateCondBr(b.CreateICmpEQ(done_index, zero), done_valid, done_invalid);
            b.SetInsertPoint(done_valid);
            return_i32(b, 0);
            b.SetInsertPoint(done_invalid);
            return_i32(b, -1);
            b.SetInsertPoint(invalid);
            return_i32(b, -1);
            b.SetInsertPoint(active);
            auto* index_addr = b.CreateInBoundsGEP(
                i64, frame, llvm::ConstantInt::get(i64, 1));
            auto* index = b.CreateLoad(i64, index_addr, "yield.index");
            auto* exhausted = llvm::BasicBlock::Create(context, "exhausted", next);
            auto* yield_dispatch = llvm::BasicBlock::Create(context, "yield.dispatch", next);
            auto* invalid_index = llvm::BasicBlock::Create(context, "invalid.index.range", next);
            auto* yield_count = llvm::ConstantInt::get(i64, generator.yields.size());
            auto* in_range = b.CreateICmpULT(index, yield_count);
            auto* at_end = b.CreateICmpEQ(index, yield_count);
            auto* non_yield = llvm::BasicBlock::Create(context, "non.yield", next);
            b.CreateCondBr(in_range, yield_dispatch, non_yield);
            b.SetInsertPoint(non_yield);
            b.CreateCondBr(at_end, exhausted, invalid_index);
            b.SetInsertPoint(invalid_index);
            return_i32(b, -1);
            b.SetInsertPoint(exhausted);
            b.CreateStore(done_state, frame);
            b.CreateStore(zero, index_addr);
            return_i32(b, 0);
            b.SetInsertPoint(yield_dispatch);
            auto* bad_index = llvm::BasicBlock::Create(context, "bad.index", next);
            auto* index_switch = b.CreateSwitch(index, bad_index,
                static_cast<unsigned>(generator.yields.size()));
            for (std::size_t i = 0; i < generator.yields.size(); ++i) {
                auto* emit = llvm::BasicBlock::Create(
                    context, "yield." + std::to_string(i), next);
                index_switch->addCase(llvm::ConstantInt::get(i64, i), emit);
                b.SetInsertPoint(emit);
                b.CreateStore(
                    llvm::ConstantInt::getSigned(i64, generator.yields[i]), out);
                b.CreateStore(llvm::ConstantInt::get(i64, i + 1), index_addr);
                return_i32(b, 1);
            }
            b.SetInsertPoint(bad_index);
            return_i32(b, -1);
        }

        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", close));
            auto* frame = close->getArg(0);
            auto* nonnull = llvm::BasicBlock::Create(context, "nonnull", close);
            auto* null_invalid = llvm::BasicBlock::Create(context, "null.invalid", close);
            b.CreateCondBr(
                b.CreateICmpNE(frame, llvm::ConstantPointerNull::get(
                    llvm::cast<llvm::PointerType>(loan_ptr))),
                nonnull, null_invalid);
            b.SetInsertPoint(null_invalid);
            return_i32(b, -1);
            b.SetInsertPoint(nonnull);
            auto* state = b.CreateLoad(i64, frame, "state");
            auto* active = llvm::BasicBlock::Create(context, "active", close);
            auto* done = llvm::BasicBlock::Create(context, "done", close);
            auto* invalid = llvm::BasicBlock::Create(context, "invalid", close);
            auto* state_switch = b.CreateSwitch(state, invalid, 2);
            state_switch->addCase(active_state, active);
            state_switch->addCase(done_state, done);
            b.SetInsertPoint(active);
            b.CreateStore(done_state, frame);
            b.CreateStore(zero, b.CreateInBoundsGEP(i64, frame,
                llvm::ConstantInt::get(i64, 1)));
            return_i32(b, 1);
            b.SetInsertPoint(done);
            auto* done_index_addr = b.CreateInBoundsGEP(
                i64, frame, llvm::ConstantInt::get(i64, 1));
            auto* done_index = b.CreateLoad(i64, done_index_addr, "done.index");
            auto* done_valid = llvm::BasicBlock::Create(context, "done.valid", close);
            auto* done_invalid = llvm::BasicBlock::Create(context, "done.invalid", close);
            b.CreateCondBr(b.CreateICmpEQ(done_index, zero), done_valid, done_invalid);
            b.SetInsertPoint(done_valid);
            return_i32(b, 0);
            b.SetInsertPoint(done_invalid);
            return_i32(b, -1);
            b.SetInsertPoint(invalid);
            return_i32(b, -1);
        }
    }

    // First compiler-generated heap continuation: exactly one frame-owned
    // scalar updated at a committed loop backedge. There is no actor or
    // scheduler admission here. The host owns the frame and must dispatch
    // on a single carrier with a strictly bounded fuel allowance.
    for (const auto& loop : source.cooperative_loops) {
        if (wasm32_target)
            throw std::runtime_error("wasm32 resumable source loop is unsupported");
        auto* i32 = llvm::Type::getInt32Ty(context);
        const std::string prefix = "oreslang_rt_" + loop.name + "_";
        auto* frame_type = loan_ptr;
        auto* initialize = llvm::Function::Create(
            llvm::FunctionType::get(i32, {frame_type}, false),
            llvm::Function::ExternalLinkage, prefix + "init", module);
        auto* resume = llvm::Function::Create(
            llvm::FunctionType::get(i32, {frame_type, i64}, false),
            llvm::Function::ExternalLinkage, prefix + "resume", module);
        auto* cancel = llvm::Function::Create(
            llvm::FunctionType::get(i32, {frame_type}, false),
            llvm::Function::ExternalLinkage, prefix + "cancel", module);
        auto* zero = llvm::ConstantInt::get(i64, 0);
        auto* one = llvm::ConstantInt::get(i64, 1);
        auto* two = llvm::ConstantInt::get(i64, 2);
        auto* max_fuel = llvm::ConstantInt::get(i64,
            ::oreslang::runtime::SourceCooperationQuantum::kMaxBackedgesPerDispatch);
        auto* init_value = llvm::ConstantInt::getSigned(i64, loop.initial);

        // INIT: only an uninitialized (zero-tagged) frame can be published.
        // Reinitializing a cancelled or active frame would resurrect work.
        {
            auto* entry = llvm::BasicBlock::Create(context, "entry", initialize);
            auto* publish = llvm::BasicBlock::Create(context, "publish", initialize);
            auto* invalid = llvm::BasicBlock::Create(context, "invalid", initialize);
            llvm::IRBuilder<> b(entry);
            auto* frame = initialize->getArg(0);
            auto* tag = b.CreateLoad(i64, frame, "state");
            auto* fresh = b.CreateICmpEQ(tag, zero);
            b.CreateCondBr(fresh, publish, invalid);
            b.SetInsertPoint(publish);
            auto* counter = b.CreateInBoundsGEP(i64, frame, one);
            b.CreateStore(init_value, counter);
            b.CreateStore(one, frame);
            b.CreateRet(llvm::ConstantInt::get(i32, 1));
            b.SetInsertPoint(invalid);
            b.CreateRet(llvm::ConstantInt::get(i32, 0));
        }
        // RESUME: cap the number of guest iterations independently of
        // untrusted host fuel; report YIELD only after a committed update.
        {
            auto* entry = llvm::BasicBlock::Create(context, "entry", resume);
            auto* body = llvm::BasicBlock::Create(context, "body", resume);
            auto* iteration = llvm::BasicBlock::Create(context, "iteration", resume);
            auto* handoff = llvm::BasicBlock::Create(context, "handoff", resume);
            auto* invalid = llvm::BasicBlock::Create(context, "invalid", resume);
            llvm::IRBuilder<> b(entry);
            auto* frame = resume->getArg(0);
            auto* fuel = resume->getArg(1);
            auto* state = b.CreateLoad(i64, frame, "state");
            auto* active = b.CreateICmpEQ(state, one);
            auto* valid_fuel = b.CreateICmpSGT(fuel, zero);
            b.CreateCondBr(b.CreateAnd(active, valid_fuel), body, invalid);
            b.SetInsertPoint(body);
            auto* bounded = b.CreateSelect(b.CreateICmpUGT(fuel, max_fuel),
                                            max_fuel, fuel, "bounded.fuel");
            b.CreateBr(iteration);
            b.SetInsertPoint(iteration);
            auto* remaining = b.CreatePHI(i64, 2, "remaining");
            remaining->addIncoming(bounded, body);
            auto* counter = b.CreateInBoundsGEP(i64, frame, one);
            auto* current = b.CreateLoad(i64, counter, "committed.counter");
            // Match the existing native i64 arithmetic: LLVM add without
            // 'nsw' or 'nuw' wraps modulo 2^64. Do not silently introduce
            // saturation into the resumable form of the same expression.
            // A guest-visible update is committed before the next yield.
            auto* next = b.CreateAdd(current, one, "next.counter");
            b.CreateStore(next, counter);
            auto* left = b.CreateSub(remaining, one);
            auto* expired = b.CreateICmpEQ(left, zero);
            b.CreateCondBr(expired, handoff, iteration);
            remaining->addIncoming(left, iteration);
            b.SetInsertPoint(handoff);
            b.CreateRet(llvm::ConstantInt::get(i32, 1)); // yielded
            b.SetInsertPoint(invalid);
            b.CreateRet(llvm::ConstantInt::getSigned(i32, -1));
        }
        // Cancellation is a trusted owner-turn action. Never interrupt
        // an in-flight native stack or revive a previously cancelled frame.
        {
            auto* entry = llvm::BasicBlock::Create(context, "entry", cancel);
            auto* retired = llvm::BasicBlock::Create(context, "retired", cancel);
            auto* invalid = llvm::BasicBlock::Create(context, "invalid", cancel);
            llvm::IRBuilder<> b(entry);
            auto* frame = cancel->getArg(0);
            b.CreateCondBr(b.CreateICmpEQ(b.CreateLoad(i64, frame), one),
                           retired, invalid);
            b.SetInsertPoint(retired);
            b.CreateStore(two, frame);
            b.CreateStore(zero, b.CreateInBoundsGEP(i64, frame, one));
            b.CreateRet(llvm::ConstantInt::get(i32, 1));
            b.SetInsertPoint(invalid);
            b.CreateRet(llvm::ConstantInt::get(i32, 0));
        }
    }

    // Native source actors execute only on OresVM scheduler turns. The
    // portable guest below uses an independent, no-import single-actor ABI.
    std::vector<std::pair<llvm::Function*, actor_panic_v1::HandlerSites>> actorPanicSites;
    if (!wasm32_target) for (const auto& actor : source.actors) {
        // Code-image descriptor v1: lets a trusted hot-deploy loader check
        // that an independently compiled image targets the same actor-owned
        // heap layout and DATA protocol before publishing its handler.
        {
            namespace img = atto::actor_image_v1;
            auto* words = llvm::ArrayType::get(i64, img::kWords);
            const std::uint64_t values[img::kWords] = {
                img::kMagic, img::kAbiVersion, actor.fields.size(),
                img::fnv1a64(img::state_schema_canonical(actor)),
                img::fnv1a64(img::protocol_canonical(actor)),
                img::flags(actor), img::fnv1a64(img::supervisor_protocol_canonical(actor)),
                // Heap slots the runtime opens: fields plus handler-owned
                // temporaries (must match the spawn lowering above).
                img::slot_capacity(actor)};
            std::vector<llvm::Constant*> init;
            for (std::uint64_t v : values) init.push_back(llvm::ConstantInt::get(i64, v));
            auto* descriptor = new llvm::GlobalVariable(module, words, true,
                llvm::GlobalValue::ExternalLinkage, llvm::ConstantArray::get(words, init),
                "atto_actor_" + actor.name + "_abi_v1");
            descriptor->setAlignment(llvm::Align(8));
            const auto export_table = [&](const std::vector<std::uint64_t>& table, const char* suffix) {
                auto* table_type = llvm::ArrayType::get(i64, table.size());
                std::vector<llvm::Constant*> table_init;
                for (std::uint64_t v : table) table_init.push_back(llvm::ConstantInt::get(i64, v));
                auto* exported = new llvm::GlobalVariable(module, table_type, true,
                    llvm::GlobalValue::ExternalLinkage, llvm::ConstantArray::get(table_type, table_init),
                    "atto_actor_" + actor.name + suffix);
                exported->setAlignment(llvm::Align(8));
            };
            // Per-field table for derived state migrations.
            export_table(img::field_table(actor), "_fields_v1");
            if (img::has_traits(actor)) export_table(img::traits_table(actor), "_traits_v1");
            emit_actor_migrations(module, actor);
        }
        auto* ctor = actorInits.at(actor.name);
        llvm::BasicBlock* initial = llvm::BasicBlock::Create(context, "entry", ctor);
        llvm::IRBuilder<> init(initial);
        if (actor.explicit_frame_budget) {
            auto configure = module.getOrInsertFunction("oreslang_source_actor_frame_configure",
                llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i32, i32}, false));
            init.CreateCall(configure, {llvm::ConstantInt::get(i32, actor.frame_budget),
                                        llvm::ConstantInt::get(i32, actor.lifetime_frame_budget)});
        }
        auto a = ctor->arg_begin();
        llvm::Value* heap = &*a++;
        llvm::Value* domain = &*a++;
        llvm::Value* epoch = &*a++;
        const std::unordered_map<std::string, llvm::Value*> noStorage;
        const std::unordered_map<std::string, llvm::Function*> noFunctions;
        const auto admit_init = [&](llvm::Value* admitted) {
            auto* denied = llvm::BasicBlock::Create(context, "init.denied", ctor);
            auto* ok = llvm::BasicBlock::Create(context, "init.ok", ctor);
            init.CreateCondBr(init.CreateICmpNE(admitted, llvm::ConstantInt::get(i32, 0)),
                              ok, denied);
            init.SetInsertPoint(denied);
            init.CreateCall(module.getOrInsertFunction("oreslang_source_actor_panic",
                llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false)));
            init.CreateRetVoid();
            init.SetInsertPoint(ok);
        };
        std::vector<llvm::Value*> initialValues;
        for (std::size_t i=0; i<actor.fields.size(); ++i) {
            const auto& field=actor.fields[i];
            llvm::Value* initialValue = lower(*field.initializer, init, i64,
                noStorage, noStorage, noFunctions);
            initialValues.push_back(initialValue);
            admit_init(init.CreateCall(fieldInit,
                {heap, domain, epoch, llvm::ConstantInt::get(i64, i), initialValue,
                 llvm::ConstantInt::get(i32, field.field_mutable ? 1 : 0)}));
        }
        // on_start runs inside the constructor turn, so the runtime already
        // holds every message until it returns, and a panic in it fails the
        // activation instead of publishing a half-started actor.
        if (actor.on_start) {
            std::unordered_map<std::string, llvm::Value*> slots, no_fields;
            for (std::size_t i = 0; i < actor.fields.size(); ++i) {
                auto* slot = init.CreateAlloca(i64, nullptr, actor.fields[i].name + ".slot");
                init.CreateStore(initialValues[i], slot);
                slots.emplace(actor.fields[i].name, slot);
            }
            for (const auto& step : actor.on_start->actor_field_writes) {
                auto* value = lower(*step.expression, init, i64, slots, no_fields, declarations);
                if (step.binds_local) {
                    auto* slot = init.CreateAlloca(i64, nullptr, step.field + ".slot");
                    init.CreateStore(value, slot);
                    slots.emplace(step.field, slot);
                    continue;
                }
                const auto field = std::find_if(actor.fields.begin(), actor.fields.end(),
                    [&](const LocalBinding& f) { return f.name == step.field; });
                if (field == actor.fields.end() || !field->field_mutable)
                    throw std::runtime_error("invalid actor on_start field write lowering");
                admit_init(init.CreateCall(fieldWrite, {heap, domain, epoch,
                    llvm::ConstantInt::get(i64, std::distance(actor.fields.begin(), field)), value}));
                init.CreateStore(value, slots.at(step.field));
            }
            actor_panic_v1::HandlerSites sites;
            sites.note(*ctor, {});
            actorPanicSites.emplace_back(ctor, std::move(sites));
        }
        init.CreateRetVoid();

        if (actor.hosted_socket_deadline_ns) continue;
        auto* handler = actorHandlers.at(actor.name);
        if (actor.sealed_state) {
            // Each segment is a physical actor turn. Heap state is re-read at
            // entry, and only a compiler-typed invocation frame crosses the
            // timer. No state guard or mutable state pointer crosses a WAKE.
            std::vector<std::string> saved;
            std::size_t split = actor.http_steps.size();
            for (std::size_t i = 0; i < actor.http_steps.size(); ++i) {
                const auto& step = actor.http_steps[i];
                if (step.kind == ActorHttpStep::Kind::Sleep) { split = i; break; }
                if (step.kind == ActorHttpStep::Kind::Claim) {
                    saved.push_back(native_http_method_slot); saved.push_back(native_http_target_slot);
                } else if (step.kind == ActorHttpStep::Kind::Body) saved.push_back(actor.http_body_binding);
                else if (step.kind == ActorHttpStep::Kind::Guard) {
                    const auto& guard = actor.state_guards.at(step.operand);
                    if (!guard.result_binding.empty()) saved.push_back(guard.result_binding);
                }
            }
            if (actor.http_timer_continuation) {
                if (split == actor.http_steps.size())
                    throw std::runtime_error("native timer receive has no suspension point");
                std::unordered_set<std::string> live_after;
                std::function<void(const Expression*)> read = [&](const Expression* expression) {
                    if (!expression) return;
                    if (expression->kind == Expression::Kind::Variable) live_after.insert(expression->name);
                    read(expression->left.get()); read(expression->right.get());
                    read(expression->condition.get()); read(expression->condition_lhs.get());
                    read(expression->condition_rhs.get()); read(expression->when_true.get());
                    read(expression->when_false.get());
                    for (const auto& arg : expression->arguments) read(arg.get());
                };
                std::function<void(const ActorStateAction&)> reads_action = [&](const ActorStateAction& action) {
                    read(action.expression.get());
                    for (const auto& child : action.then_actions) reads_action(child);
                    for (const auto& child : action.else_actions) reads_action(child);
                };
                for (std::size_t i = split + 1; i < actor.http_steps.size(); ++i) {
                    const auto& step = actor.http_steps[i];
                    if (step.kind == ActorHttpStep::Kind::Guard) {
                        const auto& guard = actor.state_guards.at(step.operand);
                        for (const auto& action : guard.actions) reads_action(action);
                        read(guard.result.get());
                    } else if (step.kind == ActorHttpStep::Kind::Header) {
                        const auto& header = actor.http_header_writes.at(step.operand);
                        read(header.name.get()); read(header.value.get());
                    }
                }
                read(actor.http_response->status.get()); read(actor.http_response->content_type.get());
                read(actor.http_response->body.get());
                saved.erase(std::remove_if(saved.begin(), saved.end(), [&](const std::string& name) {
                    return !live_after.count(name);
                }), saved.end());
                if (saved.size() > 32)
                    throw std::runtime_error("native timer receive frame exceeds 32 typed invocation slots");
            }
            auto* resume = actor.http_timer_continuation
                ? llvm::Function::Create(handler->getFunctionType(), llvm::Function::ExternalLinkage,
                    "oreslang_actor_" + actor.name + "_http_resume_string", module)
                : nullptr;
            auto emit_segment = [&](llvm::Function* segment, bool resumed) {
                auto* entry = llvm::BasicBlock::Create(context, "entry", segment);
                llvm::IRBuilder<> b(entry);
                auto* denied = llvm::BasicBlock::Create(context, "http.segment.denied", segment);
                llvm::IRBuilder<> failure(denied);
                failure.CreateRet(llvm::ConstantInt::get(i64, 0));
                RegionMoveLowering checked;
                checked.checked_failure = denied;
                auto guard_frame = [&](llvm::Value* admitted, const std::string& name) {
                    auto* ok = llvm::BasicBlock::Create(context, name + ".ok", segment);
                    b.CreateCondBr(b.CreateICmpNE(admitted, llvm::ConstantInt::get(i32, 0)), ok, denied);
                    b.SetInsertPoint(ok);
                };
                auto args = segment->arg_begin();
                llvm::Value* heap = &*args++;
                llvm::Value* domain = &*args++;
                llvm::Value* epoch = &*args++;
                llvm::Value* incoming = &*args++;
                if (resumed) {
                    auto* valid = llvm::BasicBlock::Create(context, "http.resume.pc.valid", segment);
                    auto* invalid = llvm::BasicBlock::Create(context, "http.resume.pc.invalid", segment);
                    b.CreateCondBr(b.CreateICmpEQ(incoming, llvm::ConstantInt::get(i64, 1)), valid, invalid);
                    b.SetInsertPoint(invalid);
                    auto panic = module.getOrInsertFunction("oreslang_source_actor_panic",
                        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false));
                    b.CreateCall(panic); b.CreateRet(llvm::ConstantInt::get(i64, 0));
                    b.SetInsertPoint(valid);
                }
                guard_frame(b.CreateCall(actorFramePush), "http.segment.frame.push");
                llvm::Value* ticket = nullptr;
                if (!resumed) {
                    auto* slot = b.CreateAlloca(i64, nullptr, "http.segment.ticket");
                    guard_frame(b.CreateCall(actorFrameStoreString, {incoming}), "http.segment.frame.store");
                    guard_frame(b.CreateCall(actorFrameLoadString, {slot}), "http.segment.frame.load");
                    ticket = b.CreateLoad(i64, slot);
                }
                std::unordered_map<std::string, llvm::Value*> values;
                const std::unordered_map<std::string, llvm::Value*> no_fields;
                auto slot_for = [&](const std::string& name) {
                    auto* slot = entry_alloca(b, i64, nullptr, name + ".http.slot");
                    if (!values.emplace(name, slot).second)
                        throw std::runtime_error("duplicate typed HTTP receive slot");
                    return slot;
                };
                // A resumed receive sees the latest actor-incarnation state,
                // including completed critical writes by other receives.
                for (std::size_t i = 0; i < actor.fields.size(); ++i) {
                    auto* slot = slot_for(actor.fields[i].name);
                    guard_frame(b.CreateCall(fieldRead, {heap, domain, epoch,
                        llvm::ConstantInt::get(i64, i), slot}), "http.state.read");
                }
                if (resumed) {
                    auto load = module.getOrInsertFunction("oreslang_source_actor_frame_http_load_local",
                        llvm::FunctionType::get(i32, {i64, native_ptr}, false));
                    for (std::size_t i = 0; i < saved.size(); ++i)
                        guard_frame(b.CreateCall(load, {llvm::ConstantInt::get(i64, i), slot_for(saved[i])}),
                            "http.resume.local");
                }
                auto value = [&](const Expression& expr) {
                    return lower(expr, b, i64, values, no_fields, declarations, &checked);
                };
                for (std::size_t i = resumed ? split + 1 : 0;
                        i < (resumed ? actor.http_steps.size() : split); ++i) {
                    const auto& step = actor.http_steps[i];
                    switch (step.kind) {
                        case ActorHttpStep::Kind::Claim: {
                            auto claim = module.getOrInsertFunction("oreslang_source_actor_frame_http_claim",
                                llvm::FunctionType::get(i32, {i64, native_ptr, native_ptr}, false));
                            auto* method = slot_for(native_http_method_slot);
                            auto* target = slot_for(native_http_target_slot);
                            guard_frame(b.CreateCall(claim, {ticket, method, target}), "http.segment.claim");
                            break;
                        }
                        case ActorHttpStep::Kind::Body: {
                            auto body = module.getOrInsertFunction("oreslang_source_actor_frame_http_body_text",
                                llvm::FunctionType::get(i32, {native_ptr}, false));
                            guard_frame(b.CreateCall(body, {slot_for(actor.http_body_binding)}), "http.segment.body");
                            break;
                        }
                        case ActorHttpStep::Kind::Guard: {
                            const auto& state_guard = actor.state_guards.at(step.operand);
                            std::unordered_set<std::string> writes;
                            std::function<void(const ActorStateAction&)> action;
                            action = [&](const ActorStateAction& item) {
                                if (item.kind == ActorStateAction::Kind::Write) {
                                    b.CreateStore(value(*item.expression), values.at(item.field));
                                    writes.insert(item.field);
                                    return;
                                }
                                auto* yes = llvm::BasicBlock::Create(context, "state.guard.yes", segment);
                                auto* no = llvm::BasicBlock::Create(context, "state.guard.no", segment);
                                auto* join = llvm::BasicBlock::Create(context, "state.guard.join", segment);
                                b.CreateCondBr(b.CreateICmpNE(value(*item.expression),
                                    llvm::ConstantInt::get(i64, 0)), yes, no);
                                b.SetInsertPoint(yes);
                                for (const auto& child : item.then_actions) action(child);
                                b.CreateBr(join);
                                b.SetInsertPoint(no);
                                for (const auto& child : item.else_actions) action(child);
                                b.CreateBr(join);
                                b.SetInsertPoint(join);
                            };
                            for (const auto& item : state_guard.actions) action(item);
                            if (state_guard.result) {
                                auto* result = value(*state_guard.result);
                                b.CreateStore(result, slot_for(state_guard.result_binding));
                            }
                            // Commit only checked state writes at the end of
                            // this critical loan, before releasing the lane.
                            for (std::size_t field = 0; field < actor.fields.size(); ++field)
                                if (writes.count(actor.fields[field].name))
                                    guard_frame(b.CreateCall(fieldWrite, {heap, domain, epoch,
                                        llvm::ConstantInt::get(i64, field),
                                        b.CreateLoad(i64, values.at(actor.fields[field].name))}),
                                        "http.state.write");
                            break;
                        }
                        case ActorHttpStep::Kind::Header: {
                            const auto& header = actor.http_header_writes.at(step.operand);
                            auto set_header = module.getOrInsertFunction("oreslang_source_actor_frame_http_set_header",
                                llvm::FunctionType::get(i32, {i64, i64}, false));
                            auto* name = value(*header.name);
                            auto* text = value(*header.value);
                            guard_frame(b.CreateCall(set_header, {name, text}), "http.segment.header");
                            break;
                        }
                        case ActorHttpStep::Kind::Sleep:
                            throw std::runtime_error("invalid timer inside compiled HTTP segment");
                    }
                }
                auto healthy = module.getOrInsertFunction("ores_string_region_is_healthy",
                    llvm::FunctionType::get(i32, {}, false));
                if (!resumed && actor.http_timer_continuation) {
                    guard_frame(b.CreateCall(healthy), "http.segment.string.region");
                    auto store = module.getOrInsertFunction("oreslang_source_actor_frame_http_store_local",
                        llvm::FunctionType::get(i32, {i64, i64}, false));
                    for (std::size_t i = 0; i < saved.size(); ++i)
                        guard_frame(b.CreateCall(store, {llvm::ConstantInt::get(i64, i),
                            b.CreateLoad(i64, values.at(saved[i]))}), "http.suspend.local");
                    auto sleep = module.getOrInsertFunction("oreslang_source_actor_frame_http_suspend_timer",
                        llvm::FunctionType::get(i32, {i64, i64}, false));
                    guard_frame(b.CreateCall(sleep, {llvm::ConstantInt::get(i64, actor.http_steps[split].operand),
                        llvm::ConstantInt::get(i64, 1)}), "http.suspend.timer");
                } else {
                    const auto& response = *actor.http_response;
                    auto* status = value(*response.status);
                    llvm::Value* body = nullptr;
                    if (!response.forwarder.empty()) body = value(*response.body);
                    auto* content = value(*response.content_type);
                    if (!body) body = value(*response.body);
                    auto respond = module.getOrInsertFunction("oreslang_source_actor_frame_http_respond",
                        llvm::FunctionType::get(i32, {i64, i64, i64}, false));
                    guard_frame(b.CreateCall(respond, {status, content, body}), "http.segment.respond");
                    if (response.end_after_response) {
                        auto terminal = module.getOrInsertFunction("oreslang_source_actor_frame_http_end_after_response",
                            llvm::FunctionType::get(i32, {}, false));
                        guard_frame(b.CreateCall(terminal), "http.segment.end.after.response");
                    }
                    guard_frame(b.CreateCall(healthy), "http.segment.string.region");
                }
                guard_frame(b.CreateCall(actorFramePop), "http.segment.frame.pop");
                b.CreateRet(llvm::ConstantInt::get(i64, 0));
            };
            emit_segment(handler, false);
            if (resume) emit_segment(resume, true);
            continue;
        }
        llvm::BasicBlock* entry = llvm::BasicBlock::Create(context, "entry", handler);
        llvm::IRBuilder<> builder(entry);
        if (const auto resume = actorTaskResumes.find(actor.name);
                resume != actorTaskResumes.end()) {
            // DATA owns no source values across this capture-free suspension.
            // TASK returns a checked scalar into the actor arena. The guest's
            // explicit 'return await' is entered on the later WAKE turn.
            RegionMoveLowering task_context;
            task_context.checked_failure =
                llvm::BasicBlock::Create(context, "task.arithmetic.failure", handler);
            auto* result = lower(*actor.on_message.source_tasks.front().result,
                builder, i64, noStorage, noStorage, noFunctions, &task_context);
            builder.CreateStore(result, handler->getArg(0));
            builder.CreateRet(builder.getInt32(1));
            builder.SetInsertPoint(task_context.checked_failure);
            builder.CreateRet(builder.getInt32(0));
            builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", resume->second));
            builder.CreateRet(resume->second->getArg(0));
            continue;
        }
        auto args = handler->arg_begin();
        llvm::Value* actorHeap = &*args++;
        llvm::Value* currentDomain = &*args++;
        llvm::Value* currentEpoch = &*args++;
        llvm::Value* incoming = &*args++;
        // Actor-owned frame entry/exit is emitted by LLVM, not discovered via
        // reflection or host-side interpretation. Fail closed before user
        // effects if frame quota/admission fails. This v1 profile supports
        // synchronous scalar handlers only, not pinned suspendable locals.
        auto guard_frame = [&](llvm::Value* admitted, const std::string& name) {
            auto* ok = llvm::BasicBlock::Create(context, name + ".ok", handler);
            auto* denied = llvm::BasicBlock::Create(context, name + ".denied", handler);
            builder.CreateCondBr(
                builder.CreateICmpNE(admitted, llvm::ConstantInt::get(i32, 0)),
                ok, denied);
            builder.SetInsertPoint(denied);
            builder.CreateRet(llvm::ConstantInt::get(i64, 0));
            builder.SetInsertPoint(ok);
        };
        guard_frame(builder.CreateCall(actorFramePush), "actor.frame.push");
        std::unordered_map<std::string, llvm::Value*> values, emptyFields;
        const std::string param = actor.on_message.parameters[0].name;
        llvm::Value* pslot = builder.CreateAlloca(i64, nullptr, param + ".slot");
        const bool string_mail = actor.ingress == ActorIngress::MailString;
        guard_frame(builder.CreateCall(string_mail ? actorFrameStoreString : actorFrameStore,
            {incoming}), "actor.frame.store");
        guard_frame(builder.CreateCall(string_mail ? actorFrameLoadString : actorFrameLoad,
            {builder.CreatePointerCast(pslot, native_ptr)}), "actor.frame.load");
        values.emplace(param, pslot);
        if (actor.claims_http_exchange) {
            auto* method_slot = builder.CreateAlloca(i64, nullptr, "http.exchange.method");
            auto* target_slot = builder.CreateAlloca(i64, nullptr, "http.exchange.target");
            if (actor.unary_http) {
                auto claim = module.getOrInsertFunction("oreslang_source_actor_frame_http_claim_unary",
                    llvm::FunctionType::get(i32, {native_ptr, native_ptr}, false));
                guard_frame(builder.CreateCall(claim, {method_slot, target_slot}), "http.unary.claim");
            } else {
                auto claim = module.getOrInsertFunction("oreslang_source_actor_frame_http_claim",
                    llvm::FunctionType::get(i32, {i64, native_ptr, native_ptr}, false));
                auto* ticket = builder.CreateLoad(i64, pslot, "http.exchange.ticket");
                guard_frame(builder.CreateCall(claim, {ticket, method_slot, target_slot}), "http.exchange.claim");
            }
            values.emplace(native_http_method_slot, method_slot);
            values.emplace(native_http_target_slot, target_slot);
        }
        if (!actor.http_body_binding.empty()) {
            auto body_text = module.getOrInsertFunction("oreslang_source_actor_frame_http_body_text",
                llvm::FunctionType::get(i32, {native_ptr}, false));
            auto* body_slot = builder.CreateAlloca(i64, nullptr, actor.http_body_binding + ".slot");
            guard_frame(builder.CreateCall(body_text, {body_slot}), "http.exchange.body_text");
            values.emplace(actor.http_body_binding, body_slot);
        }
        std::vector<llvm::Value*> actor_owned_tokens;
        // Unlike frame failures, a denied heap operation has not yet
        // signalled the actor runtime. Release only already-live temporaries.
        auto guard_heap = [&](llvm::Value* admitted, bool allocating = false) {
            auto* denied = llvm::BasicBlock::Create(context,
                allocating ? "alloc.denied" : "field.denied", handler);
            auto* ok = llvm::BasicBlock::Create(context, "heap.ok", handler);
            builder.CreateCondBr(builder.CreateICmpNE(admitted, llvm::ConstantInt::get(i32, 0)),
                                 ok, denied);
            builder.SetInsertPoint(denied);
            for (auto it = actor_owned_tokens.rbegin(); it != actor_owned_tokens.rend(); ++it)
                builder.CreateCall(actorScopedDrop, {actorHeap, currentDomain, currentEpoch, *it});
            auto panic = module.getOrInsertFunction("oreslang_source_actor_panic",
                llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false));
            builder.CreateCall(panic);
            builder.CreateRet(llvm::ConstantInt::get(i64, 0));
            builder.SetInsertPoint(ok);
        };
        for (std::size_t i=0; i<actor.fields.size(); ++i) {
            const auto& field = actor.fields[i];
            llvm::Value* slot = builder.CreateAlloca(i64, nullptr, field.name + ".slot");
            guard_heap(builder.CreateCall(fieldRead, {
                actorHeap, currentDomain, currentEpoch, llvm::ConstantInt::get(i64, i),
                builder.CreatePointerCast(slot, native_ptr)}));
            values.emplace(field.name, slot);
        }
        if (!actor.http_header_writes.empty()) {
            auto set_header = module.getOrInsertFunction("oreslang_source_actor_frame_http_set_header",
                llvm::FunctionType::get(i32, {i64, i64}, false));
            for (const auto& header : actor.http_header_writes) {
                auto* name = lower(*header.name, builder, i64, values, emptyFields, declarations);
                auto* value = lower(*header.value, builder, i64, values, emptyFields, declarations);
                guard_frame(builder.CreateCall(set_header, {name, value}), "http.exchange.set_header");
            }
        }
        // Checked failures below leave through the runtime instead of trapping.
        actor_panic_v1::HandlerSites panic_sites;
        for (const auto& local : actor.on_message.locals) {
            if (!local.heap_owned || !local.initializer)
                throw std::runtime_error("unexpected actor handler owned-local kind");
            llvm::Value* initial = lower(*local.initializer, builder, i64,
                values, emptyFields, declarations);
            panic_sites.note(*handler, actor_owned_tokens);
            llvm::Value* token = builder.CreateAlloca(
                llvm::ArrayType::get(i64, 3), nullptr,
                local.name + ".actor.owned.token");
            // The output token becomes live only on the success edge.
            guard_heap(builder.CreateCall(actorScopedNew,
                {actorHeap, currentDomain, currentEpoch, initial, token}), true);
            // Pure reads of an immutable scalar agree with the native payload.
            llvm::Value* slot = builder.CreateAlloca(i64, nullptr,
                local.name + ".actor.owned.cached");
            builder.CreateStore(initial, slot);
            values.emplace(local.name, slot);
            actor_owned_tokens.push_back(token);
        }
        std::vector<std::pair<std::size_t, llvm::Value*>> string_turn_writes;
        for (const auto& write : actor.on_message.actor_field_writes) {
            if (write.binds_local) {
                auto* bound = lower(*write.expression, builder, i64, values, emptyFields, declarations);
                panic_sites.note(*handler, actor_owned_tokens);
                auto* slot = builder.CreateAlloca(i64, nullptr, write.field + ".slot");
                builder.CreateStore(bound, slot);
                if (!values.emplace(write.field, slot).second)
                    throw std::runtime_error("invalid actor local lowering");
                continue;
            }
            auto field = std::find_if(actor.fields.begin(), actor.fields.end(),
                [&](const LocalBinding& f) { return f.name == write.field; });
            if (field == actor.fields.end() || !field->field_mutable)
                throw std::runtime_error("invalid actor field write lowering");
            llvm::Value* value = lower(*write.expression, builder, i64, values, emptyFields, declarations);
            panic_sites.note(*handler, actor_owned_tokens);
            const std::size_t index = std::distance(actor.fields.begin(), field);
            if (string_mail) string_turn_writes.emplace_back(index, value);
            else guard_heap(builder.CreateCall(fieldWrite, {actorHeap, currentDomain, currentEpoch,
                llvm::ConstantInt::get(i64, index), value}));
            builder.CreateStore(value, values.at(write.field));
        }
        if (actor.http_response) {
            auto respond = module.getOrInsertFunction(actor.unary_http
                    ? "oreslang_source_actor_frame_http_return"
                    : "oreslang_source_actor_frame_http_respond",
                llvm::FunctionType::get(i32, {i64, i64, i64}, false));
            auto* status = lower(*actor.http_response->status, builder, i64, values, emptyFields, declarations);
            // A forwarder's arguments evaluate before its constant body.
            llvm::Value* body = nullptr;
            if (!actor.http_response->forwarder.empty())
                body = lower(*actor.http_response->body, builder, i64, values, emptyFields, declarations);
            auto* content_type = lower(*actor.http_response->content_type, builder, i64, values, emptyFields, declarations);
            if (!body)
                body = lower(*actor.http_response->body, builder, i64, values, emptyFields, declarations);
            guard_frame(builder.CreateCall(respond, {status, content_type, body}), "http.exchange.respond");
            if (actor.http_response->end_after_response) {
                auto terminal = module.getOrInsertFunction("oreslang_source_actor_frame_http_end_after_response",
                    llvm::FunctionType::get(i32, {}, false));
                guard_frame(builder.CreateCall(terminal), "http.exchange.end_after_response");
            }
        }
        llvm::Value* result = lower(*actor.on_message.result, builder, i64, values,
            emptyFields, declarations);
        if (string_mail) {
            // A failed text operation poisons its region. Publish actor
            // state only after the entire synchronous callback succeeds.
            auto healthy = module.getOrInsertFunction("ores_string_region_is_healthy",
                llvm::FunctionType::get(i32, {}, false));
            guard_frame(builder.CreateCall(healthy), "actor.string.region");
            for (const auto& [index, value] : string_turn_writes)
                guard_heap(builder.CreateCall(fieldWrite, {actorHeap, currentDomain, currentEpoch,
                    llvm::ConstantInt::get(i64, index), value}));
        }
        panic_sites.note(*handler, actor_owned_tokens);
        actorPanicSites.emplace_back(handler, std::move(panic_sites));
        // The native actor scheduler admits no next message until the current
        // synchronous handler has dropped all temporary owners in LIFO order.
        for (auto it = actor_owned_tokens.rbegin();
             it != actor_owned_tokens.rend(); ++it)
            builder.CreateCall(actorScopedDrop,
                {actorHeap, currentDomain, currentEpoch, *it});
        guard_frame(builder.CreateCall(actorFramePop), "actor.frame.pop");
        builder.CreateRet(result);
    }

    // Frozen source-qualified HTTP handler inventory. Only compiled hosted
    // receive bodies enter this private table; root handler resolution cannot
    // invent host-side route or actor metadata at invocation time.
    if (!wasm32_target && !cortex_m_target &&
            std::any_of(source.actors.begin(), source.actors.end(),
                [](const ActorDecl& actor) { return actor.http_response != nullptr; })) {
        auto* descriptor_type = llvm::StructType::create(context, "ores.source.http.actor.descriptor.v1");
        descriptor_type->setBody({i32, i32, native_ptr, i64, native_ptr, native_ptr, native_ptr,
                                  i64, i32, i32, i32, i32});
        std::vector<llvm::Constant*> entries;
        for (const auto& actor : source.actors) {
            if (!actor.http_response) continue;
            if (actor.qualified_http_name.empty())
                throw std::runtime_error("hosted HTTP actor lacks a verified source-qualified identity");
            auto* name_data = llvm::ConstantDataArray::getString(context, actor.qualified_http_name, false);
            auto* name = new llvm::GlobalVariable(module, name_data->getType(), true,
                llvm::GlobalValue::PrivateLinkage, name_data, "http.actor.source.name");
            llvm::Constant* resume = llvm::ConstantPointerNull::get(
                llvm::cast<llvm::PointerType>(native_ptr));
            if (actor.http_timer_continuation) {
                resume = module.getFunction("oreslang_actor_" + actor.name + "_http_resume_string");
                if (!resume) throw std::runtime_error("hosted HTTP actor lacks compiled timer resume entry");
            }
            entries.push_back(llvm::ConstantStruct::get(descriptor_type, {
                llvm::ConstantInt::get(i32, ORES_SOURCE_HTTP_ACTOR_ABI_V1),
                llvm::ConstantInt::get(i32, sizeof(OresSourceHttpActorDescriptorV1)),
                name, llvm::ConstantInt::get(i64, actor.qualified_http_name.size()),
                actorInits.at(actor.name), actorHandlers.at(actor.name), resume,
                llvm::ConstantInt::get(i64, actor.fields.size() + actor.on_message.locals.size()),
                llvm::ConstantInt::get(i32, actor.execution_domain == ActorExecutionDomain::Isolated
                    ? ORES_SOURCE_HTTP_ISOLATED : ORES_SOURCE_HTTP_SHARED),
                llvm::ConstantInt::get(i32, actor.unary_http ? ORES_SOURCE_HTTP_UNARY : ORES_SOURCE_HTTP_ORDINARY),
                llvm::ConstantInt::get(i32, actor.serial_receive ? ORES_SOURCE_HTTP_SERIAL : ORES_SOURCE_HTTP_REENTRANT),
                llvm::ConstantInt::get(i32, actor.http_response->end_after_response ? 1 : 0)}));
        }
        auto* table_type = llvm::ArrayType::get(descriptor_type, entries.size());
        auto* table = new llvm::GlobalVariable(module, table_type, true,
            llvm::GlobalValue::PrivateLinkage, llvm::ConstantArray::get(table_type, entries),
            "http.actor.descriptors.v1");
        auto* count = llvm::Function::Create(llvm::FunctionType::get(i64, {}, false),
            llvm::Function::ExternalLinkage, "oreslang_source_http_actor_count", module);
        llvm::IRBuilder<> count_return(llvm::BasicBlock::Create(context, "entry", count));
        count_return.CreateRet(llvm::ConstantInt::get(i64, entries.size()));
        auto* descriptor = llvm::Function::Create(llvm::FunctionType::get(i32, {i64, i64, native_ptr}, false),
            llvm::Function::ExternalLinkage, "oreslang_source_http_actor_descriptor", module);
        auto* entry = llvm::BasicBlock::Create(context, "entry", descriptor);
        auto* valid = llvm::BasicBlock::Create(context, "descriptor.valid", descriptor);
        auto* invalid = llvm::BasicBlock::Create(context, "descriptor.invalid", descriptor);
        llvm::IRBuilder<> load(entry);
        auto* index = descriptor->getArg(0);
        auto* size = descriptor->getArg(1);
        auto* output = descriptor->getArg(2);
        auto* accepted = load.CreateAnd(
            load.CreateICmpULT(index, llvm::ConstantInt::get(i64, entries.size())),
            load.CreateAnd(load.CreateICmpEQ(size, llvm::ConstantInt::get(i64, sizeof(OresSourceHttpActorDescriptorV1))),
                load.CreateIsNotNull(output)));
        load.CreateCondBr(accepted, valid, invalid);
        load.SetInsertPoint(invalid);
        load.CreateRet(llvm::ConstantInt::get(i32, 0));
        load.SetInsertPoint(valid);
        auto* address = load.CreateInBoundsGEP(table_type, table, {llvm::ConstantInt::get(i64, 0), index});
        load.CreateStore(load.CreateLoad(descriptor_type, address), output);
        load.CreateRet(llvm::ConstantInt::get(i32, 1));
    }

    // Compiler-generated Wasm guest actor v0. One module instance belongs
    // exclusively to one dedicated Worker; no native OresVM symbols/imports.
    // INIT -> ACTIVE -> STOPPED is monotonic; any illegal call traps. This
    // is NOT source ActorRef/spawn/send/suspend/supervisor lowering.
    // The tenant VM ABI repeats this per actor type, with the type's index as its kind.
    if (wasm32_target && !source.actors.empty()) for (std::size_t actor_index = 0;
            actor_index < (tenant_vm_guest ? source.actors.size() : std::size_t{1}); ++actor_index) {
        const auto& actor = source.actors[actor_index];
        const std::string export_prefix = tenant_vm_guest
            ? "oreslang_vm_actor_" + std::to_string(actor_index) + "_"
            : std::string(atto_scalar_actor_abi ? "atto_wasm_actor_" : "oreslang_wasm_actor_");
        if (atto_scalar_actor_abi) {
            for (const auto* suffix : {"init", "on_message", "teardown"})
                if (module.getNamedValue(export_prefix + suffix))
                    throw std::runtime_error("reserved Atto scalar actor ABI symbol collision");
        }
        auto* voidTy = llvm::Type::getVoidTy(context);
        auto* zero = llvm::ConstantInt::get(i64, 0);
        auto* one = llvm::ConstantInt::get(i64, 1);
        auto* two = llvm::ConstantInt::get(i64, 2);
        auto* lifecycle = new llvm::GlobalVariable(module, i64, false,
            llvm::GlobalValue::InternalLinkage, zero, "oreslang.wasm.actor.lifecycle");
        std::vector<llvm::GlobalVariable*> globals;
        // Actor M2 (restricted synchronous slice): a bounded compiler-owned
        // scalar spill frame lives in this actor INSTANCE's private Wasm
        // linear memory, NOT on an OS Worker/global host frame stack.
        // Fixed capacity: one i64 message plus up to 16 i64 field snapshots.
        // A single import-free handler is admitted per physical turn; no
        // recursive/suspended actor frames are allowed by this ABI yet.
        const std::size_t frame_cells = 1 + actor.fields.size();
        auto* frame_type = llvm::ArrayType::get(i64, frame_cells);
        auto* actor_frame = new llvm::GlobalVariable(
            module, frame_type, false, llvm::GlobalValue::InternalLinkage,
            llvm::ConstantAggregateZero::get(frame_type),
            "atto.wasm.actor.scalar.frame.v1");
        auto frame_cell = [&](llvm::IRBuilder<>& builder, std::size_t index) -> llvm::Value* {
            if (index >= frame_cells)
                throw std::runtime_error("wasm32 scalar actor frame slot out of bounds");
            return builder.CreateInBoundsGEP(frame_type, actor_frame,
                {builder.getInt32(0), builder.getInt32(static_cast<unsigned>(index))},
                "atto.actor.frame.cell");
        };
        for (const auto& field : actor.fields) {
            globals.push_back(new llvm::GlobalVariable(module, i64, false,
                llvm::GlobalValue::InternalLinkage, zero,
                "oreslang.wasm.actor.field." + field.name));
        }
        // Every export validates the guest state itself, even if a buggy
        // host invokes it after teardown or initializes twice.
        auto guard = [&](llvm::IRBuilder<>& b, llvm::Function* fn,
                         llvm::Value* expected) {
            auto* pass = llvm::BasicBlock::Create(context, "admitted", fn);
            auto* denied = llvm::BasicBlock::Create(context, "trap", fn);
            auto* state = b.CreateLoad(i64, lifecycle, "lifecycle");
            b.CreateCondBr(b.CreateICmpEQ(state, expected), pass, denied);
            b.SetInsertPoint(denied);
            // 'unreachable' alone is optimizer UB, not a reliable runtime
            // guard. Emit a real llvm.trap, which lowers to Wasm's trap
            // instruction even at -Oz; never permit duplicate INIT/TEARDOWN.
            b.CreateCall(native_trap(module));
            b.CreateUnreachable();
            b.SetInsertPoint(pass);
        };
        auto* initialize = llvm::Function::Create(
            llvm::FunctionType::get(voidTy, {}, false),
            llvm::Function::ExternalLinkage, export_prefix + "init", module);
        llvm::IRBuilder<> init(llvm::BasicBlock::Create(context, "entry", initialize));
        guard(init, initialize, zero);
        const std::unordered_map<std::string, llvm::Value*> noStorage;
        const std::unordered_map<std::string, llvm::Function*> noFunctions;
        for (std::size_t i = 0; i < actor.fields.size(); ++i) {
            auto* initial = lower(*actor.fields[i].initializer, init, i64,
                noStorage, noStorage, noFunctions);
            init.CreateStore(initial, globals[i]);
        }
        init.CreateStore(one, lifecycle);
        init.CreateRetVoid();

        auto* handler = llvm::Function::Create(
            llvm::FunctionType::get(i64, {i64}, false),
            llvm::Function::ExternalLinkage, export_prefix + "on_message", module);
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", handler));
        guard(b, handler, one);
        std::unordered_map<std::string, llvm::Value*> values, emptyFields;
        // Explicit, instance-owned Wasm linear-memory frame. Volatile
        // stores pin the private spill slots even under LLVM -Oz so this
        // cannot silently fall back to ephemeral engine-stack allocas.
        auto* paramSlot = frame_cell(b, 0);
        b.CreateStore(&*handler->arg_begin(), paramSlot)->setVolatile(true);
        values.emplace(actor.on_message.parameters[0].name, paramSlot);
        for (std::size_t i = 0; i < actor.fields.size(); ++i) {
            auto* slot = frame_cell(b, i + 1);
            b.CreateStore(b.CreateLoad(i64, globals[i]), slot)->setVolatile(true);
            values.emplace(actor.fields[i].name, slot);
        }
        for (const auto& write : actor.on_message.actor_field_writes) {
            auto field = std::find_if(actor.fields.begin(), actor.fields.end(),
                [&](const LocalBinding& f) { return f.name == write.field; });
            if (field == actor.fields.end() || !field->field_mutable)
                throw std::runtime_error("invalid wasm32 actor field write");
            auto* value = lower(*write.expression, b, i64, values, emptyFields, declarations);
            b.CreateStore(value, values.at(write.field));
        }
        auto* value = lower(*actor.on_message.result, b, i64, values,
            emptyFields, declarations);
        // Commit all private state only after evaluating the handler; no
        // host callback or suspension may interleave during this transition.
        for (std::size_t i = 0; i < actor.fields.size(); ++i)
            b.CreateStore(b.CreateLoad(i64, values.at(actor.fields[i].name)), globals[i]);
        // All scalar field state has committed. Erase the entire actor-owned
        // spill frame before responding to the host. Retain the result SSA
        // value in registers. Trap paths are terminal for this guest Worker,
        // not recoverable async continuations.
        for (std::size_t i = 0; i < frame_cells; ++i)
            b.CreateStore(zero, frame_cell(b, i))->setVolatile(true);
        b.CreateRet(value);

        if (tenant_vm_guest) {
            // The host keeps a committed copy of these outside guest memory, so an actor that fails can
            // restart from them. Reads and writes a field by index, and traps on any other index.
            auto* i32Ty = llvm::Type::getInt32Ty(context);
            auto* count = llvm::Function::Create(llvm::FunctionType::get(i32Ty, {}, false),
                llvm::Function::ExternalLinkage, export_prefix + "fields", module);
            llvm::IRBuilder<> counted(llvm::BasicBlock::Create(context, "entry", count));
            counted.CreateRet(llvm::ConstantInt::get(i32Ty, actor.fields.size()));
            const auto accessor = [&](const std::string& name, llvm::FunctionType* type, bool write) {
                auto* accessed = llvm::Function::Create(type, llvm::Function::ExternalLinkage, export_prefix + name, module);
                llvm::IRBuilder<> entry(llvm::BasicBlock::Create(context, "entry", accessed));
                auto* other = llvm::BasicBlock::Create(context, "trap", accessed);
                auto* index = &*accessed->arg_begin();
                auto* choice = entry.CreateSwitch(index, other, static_cast<unsigned>(globals.size()));
                llvm::IRBuilder<> denied(other);
                denied.CreateCall(native_trap(module));
                denied.CreateUnreachable();
                for (std::size_t i = 0; i < globals.size(); ++i) {
                    auto* block = llvm::BasicBlock::Create(context, "field", accessed);
                    choice->addCase(llvm::ConstantInt::get(i32Ty, i), block);
                    llvm::IRBuilder<> here(block);
                    if (write) {
                        here.CreateStore(accessed->getArg(1), globals[i]);
                        here.CreateRetVoid();
                    } else {
                        here.CreateRet(here.CreateLoad(i64, globals[i]));
                    }
                }
            };
            accessor("field_get", llvm::FunctionType::get(i64, {i32Ty}, false), false);
            accessor("field_set", llvm::FunctionType::get(voidTy, {i32Ty, i64}, false), true);
        }

        auto* teardown = llvm::Function::Create(
            llvm::FunctionType::get(voidTy, {}, false),
            llvm::Function::ExternalLinkage, export_prefix + "teardown", module);
        llvm::IRBuilder<> finish(llvm::BasicBlock::Create(context, "entry", teardown));
        guard(finish, teardown, one);
        for (auto* field : globals) finish.CreateStore(zero, field);
        finish.CreateStore(two, lifecycle);
        finish.CreateRetVoid();
    }
    // P0 browser FFI foundation: an annotated, public, constant-returning
    // guest Oreslang function is the ONLY source of the version value. Its
    // i64 guest ABI stays unchanged. Generate a distinct, exactly i32 C
    // entrypoint so hosts never cast a 64-bit function to a 32-bit ABI.
    // There is intentionally no opaque-handle/tab/renderer ABI here.
    for (const auto& fn : source.functions) {
        if (fn.c_export_u32_symbol.empty()) continue;
        if (wasm32_target || cortex_m_target || !source.module.empty() ||
            source.functions.size() != 1 || !source.classes.empty() ||
            !source.generators.empty() || !source.cooperative_loops.empty() ||
            !source.type_only_declarations.empty() || !source.contracts.empty() ||
            !source.imports.empty() || !source.sum_types.empty() ||
            fn.c_export_u32_symbol != "ores_browser_abi_version" ||
            fn.name == fn.c_export_u32_symbol || fn.name == "main" ||
            fn.name.find('.') != std::string::npos ||
            !fn.exported || fn.native_internal || fn.async_source_i64 ||
            !fn.method_owner.empty() || !fn.parameters.empty() ||
            !fn.generic_parameters.empty() || fn.returns_void ||
            fn.return_type != ScalarType::I64 || !fn.return_class.empty() ||
            !fn.return_sum.empty() || !fn.pending_return_type_alias.empty() ||
            fn.has_declared_effects || !fn.result ||
            fn.result->kind != Expression::Kind::Integer ||
            fn.result->integer != 1 || !fn.locals.empty() ||
            !fn.statements.empty() || !fn.early_returns.empty() ||
            !fn.actor_spawns.empty() || !fn.actor_sends.empty() ||
            !fn.actor_stops.empty() || !fn.actor_actions.empty() ||
            !fn.actor_field_writes.empty() ||
            !fn.ready_await_actor.empty() || !fn.done_await_actor.empty() ||
            !fn.ready_future_name.empty() || !fn.ready_future_actor.empty() ||
            !source.actors.empty() ||
            !fn.source_tasks.empty() || !fn.future_pipelines.empty() ||
            fn.scalar_while || fn.caught_throw_value ||
            !fn.caught_throw_defers.empty())
            throw std::runtime_error(
                "C_EXPORT_U32_REJECT: forged or unsupported browser host ABI declaration");
        // A companion plain guest i64 function must never impersonate one
        // of the browser's unimplemented C ABI entrypoints. A linker can
        // otherwise export an incorrect same-name symbol even while the
        // version trampoline is properly typed.
        for (const auto& other : source.functions) {
            if (other.name == "ores_browser_open" ||
                other.name == "ores_browser_dispatch" ||
                other.name == "ores_browser_snapshot" ||
                other.name == "ores_browser_close")
                throw std::runtime_error(
                    "C_EXPORT_U32_REJECT: unimplemented browser C symbol shadowed by guest");
        }
        // An overloaded guest family is subject to arity-based mangling.
        // This initial C ABI admits a single stable guest definition only;
        // never let adding an unrelated overload silently rename or redirect
        // the implementation behind the exported host symbol.
        if (family_sizes.at(fn.name) != 1)
            throw std::runtime_error(
                "C_EXPORT_U32_REJECT: overloaded guest export family forbidden");
        if (module.getNamedValue(fn.c_export_u32_symbol))
            throw std::runtime_error(
                "C_EXPORT_U32_REJECT: C ABI symbol collision");
        llvm::Function* guest =
            declarations.at(native_function_slot(fn.name, 0));
        if (guest->getReturnType() != i64 || guest->arg_size() != 0 ||
            guest->getLinkage() != llvm::GlobalValue::InternalLinkage)
            throw std::runtime_error(
                "C_EXPORT_U32_REJECT: guest ABI does not match checked i64() contract");
        auto* host = llvm::Function::Create(
            llvm::FunctionType::get(i32, false),
            llvm::Function::ExternalLinkage,
            fn.c_export_u32_symbol, module);
        auto* entry = llvm::BasicBlock::Create(context, "entry", host);
        auto* accepted = llvm::BasicBlock::Create(context, "u32.valid", host);
        auto* rejected = llvm::BasicBlock::Create(context, "u32.trap", host);
        llvm::IRBuilder<> b(entry);
        llvm::Value* value = b.CreateCall(guest);
        // Treat negative i64 as unsigned > UINT32_MAX; reject rather than
        // silently truncating a forged guest result.
        llvm::Value* in_range = b.CreateICmpULE(
            value, llvm::ConstantInt::get(i64, UINT32_MAX));
        b.CreateCondBr(in_range, accepted, rejected);
        b.SetInsertPoint(rejected);
        b.CreateCall(native_trap(module));
        b.CreateUnreachable();
        b.SetInsertPoint(accepted);
        b.CreateRet(b.CreateTrunc(value, i32));
    }
    if (native_main) {
        // OS/process ABI boundary: never expose i64/void Oreslang main as C main.
        // Reject invalid statuses without Unix low-byte truncation (256 -> 0).
        auto* host_main = llvm::Function::Create(
            llvm::FunctionType::get(i32, false),
            llvm::Function::ExternalLinkage, "main", module);
        auto* entry = llvm::BasicBlock::Create(context, "entry", host_main);
        llvm::IRBuilder<> builder(entry);
        llvm::Function* guest = declarations.at(native_function_slot("main", 0));
        if (actor_region_v1) {
            auto* i32 = llvm::Type::getInt32Ty(context);
            builder.CreateCall(actorRegionGuestBegin, {
                llvm::ConstantInt::get(i32, actor_region_slots),
                llvm::ConstantInt::get(i32, actor_region_stride),
                llvm::ConstantInt::get(i32, 64)});
        }
        if (bounded_scalar_recursion) {
            // This OS main invocation is the only permitted root of the
            // checked scalar graph. Clear stale state before guest entry.
            builder.CreateStore(llvm::ConstantInt::get(i64, 0), guest_frame_depth);
            builder.CreateStore(builder.getFalse(), guest_frame_exhausted);
        }
        llvm::FunctionCallee string_end;
        llvm::FunctionCallee record_end;
        if (string_runtime) {
            auto begin = module.getOrInsertFunction(
                (console_mask & 2u) ? "ores_string_region_begin_outputs" : "ores_string_region_begin",
                llvm::FunctionType::get(i64, {i64}, false));
            string_end = module.getOrInsertFunction("ores_string_region_end",
                llvm::FunctionType::get(i64, {}, false));
            auto* status = builder.CreateCall(begin, {llvm::ConstantInt::get(i64, console_mask)});
            auto* ready = llvm::BasicBlock::Create(context, "string.region.ready", host_main);
            auto* failed = llvm::BasicBlock::Create(context, "string.region.error", host_main);
            builder.CreateCondBr(builder.CreateICmpEQ(status, llvm::ConstantInt::get(i64, 0)), ready, failed);
            builder.SetInsertPoint(failed); builder.CreateRet(llvm::ConstantInt::get(i32, 1));
            builder.SetInsertPoint(ready);
        }
        if (record_runtime) {
            auto begin = module.getOrInsertFunction("ores_record_region_begin_guest", llvm::FunctionType::get(i64, {}, false));
            record_end = module.getOrInsertFunction("ores_record_region_end", llvm::FunctionType::get(i64, {}, false));
            auto* status = builder.CreateCall(begin);
            auto* ready = llvm::BasicBlock::Create(context, "record.region.ready", host_main);
            auto* failed = llvm::BasicBlock::Create(context, "record.region.error", host_main);
            builder.CreateCondBr(builder.CreateICmpEQ(status, llvm::ConstantInt::get(i64, 0)), ready, failed);
            builder.SetInsertPoint(failed);
            if (string_runtime) builder.CreateCall(string_end);
            builder.CreateRet(llvm::ConstantInt::get(i32, 1));
            builder.SetInsertPoint(ready);
        }
        llvm::Value* result = builder.CreateCall(guest);
        if (actor_region_v1)
            builder.CreateCall(actorRegionGuestEnd);
        llvm::Value* budget_exhausted = nullptr;
        if (bounded_scalar_recursion)
            budget_exhausted = builder.CreateLoad(builder.getInt1Ty(), guest_frame_exhausted,
                "atto.guest.budget.exhausted");
        llvm::Value* tasks_ok = has_source_tasks
            ? builder.CreateICmpEQ(
                builder.CreateCall(taskShutdown),
                llvm::ConstantInt::get(i32, 1),
                "source.tasks.shutdown.ok")
            : llvm::ConstantInt::getTrue(context);
        llvm::Value* records_ok = record_runtime
            ? builder.CreateICmpEQ(builder.CreateCall(record_end), llvm::ConstantInt::get(i64, 0))
            : llvm::ConstantInt::getTrue(context);
        llvm::Value* output_ok = string_runtime
            ? builder.CreateICmpEQ(builder.CreateCall(string_end), llvm::ConstantInt::get(i64, 0))
            : llvm::ConstantInt::getTrue(context);
        output_ok = builder.CreateAnd(output_ok, records_ok);
        output_ok = builder.CreateAnd(output_ok, tasks_ok);
        if (print_strict_i64) {
            if (result->getType() != i64 || module.getNamedValue("printf"))
                throw std::runtime_error("E_VERIFY_UNSUPPORTED: invalid strict result transport");
            auto* publish = llvm::BasicBlock::Create(context, "strict.publish", host_main);
            auto* failed = llvm::BasicBlock::Create(context, "strict.publish.error", host_main);
            builder.CreateCondBr(output_ok, publish, failed);
            builder.SetInsertPoint(failed);
            builder.CreateRet(llvm::ConstantInt::get(i32, 1));
            builder.SetInsertPoint(publish);
            auto* fmt = native_global_string_ptr(builder, "%lld\n", "strict.i64.format");
            auto print = module.getOrInsertFunction("printf",
                llvm::FunctionType::get(i32, {fmt->getType()}, true));
            auto* written = builder.CreateCall(print, {fmt, result});
            builder.CreateRet(builder.CreateSelect(
                builder.CreateICmpSGT(written, llvm::ConstantInt::get(i32, 0)),
                llvm::ConstantInt::get(i32, 0), llvm::ConstantInt::get(i32, 1)));
        } else if (main_it->returns_void) {
            builder.CreateRet(builder.CreateSelect(output_ok, llvm::ConstantInt::get(i32, 0), llvm::ConstantInt::get(i32, 1)));
        } else {
            llvm::Value* valid = builder.CreateICmpULE(
                result, llvm::ConstantInt::get(i64, 255), "valid.exit.status");
            valid = builder.CreateAnd(valid, output_ok);
            llvm::Value* narrowed = builder.CreateTrunc(result, i32);
            llvm::Value* ordinary_status = builder.CreateSelect(valid, narrowed,
                llvm::ConstantInt::get(i32, 1), "checked.exit.status");
            // 75 = Atto native guest-frame budget exhausted (distinct from
            // ordinary 1=invalid source exit). No process abort or signal.
            builder.CreateRet(!bounded_scalar_recursion ? ordinary_status :
                builder.CreateSelect(budget_exhausted,
                    llvm::ConstantInt::get(i32, 75), ordinary_status,
                    "atto.budget.typed.exit"));
        }
    }


    if (!isolate_entry.empty()) {
        // Isolate guest entry ABI v2: status is distinct from signed i64 output.
        // Tenant mutable state is accessed only through context callbacks.
        // No writable process-global guest state is emitted by this wrapper.
        auto* ctx_type = llvm::StructType::get(context,
            {i32, i32, i64, native_ptr, native_ptr, native_ptr});
        auto* wrapper = llvm::Function::Create(
            llvm::FunctionType::get(i32, {native_ptr, i64, native_ptr}, false),
            llvm::Function::ExternalLinkage, "ores_guest_entry", module);
        auto* entry = llvm::BasicBlock::Create(context, "entry", wrapper);
        auto* validate = llvm::BasicBlock::Create(context, "validate", wrapper);
        auto* read = llvm::BasicBlock::Create(context, "read", wrapper);
        auto* execute = llvm::BasicBlock::Create(context, "execute", wrapper);
        auto* success = llvm::BasicBlock::Create(context, "success", wrapper);
        auto* bad_context = llvm::BasicBlock::Create(context, "bad.context", wrapper);
        auto* bad_load = llvm::BasicBlock::Create(context, "bad.load", wrapper);
        auto* bad_store = llvm::BasicBlock::Create(context, "bad.store", wrapper);
        auto* bad_arithmetic = llvm::BasicBlock::Create(context, "bad.arithmetic", wrapper);
        llvm::IRBuilder<> b(entry);
        auto* ctx = wrapper->getArg(0);
        auto* input = wrapper->getArg(1);
        auto* out = wrapper->getArg(2);
        auto* pointers_valid = b.CreateAnd(b.CreateIsNotNull(ctx),
                                           b.CreateIsNotNull(out));
        b.CreateCondBr(pointers_valid, validate, bad_context);
        b.SetInsertPoint(validate);
        auto* typed_ctx = b.CreateBitCast(ctx, ctx_type->getPointerTo());
        auto* version = b.CreateLoad(i32, b.CreateStructGEP(ctx_type, typed_ctx, 0));
        auto* slots = b.CreateLoad(i32, b.CreateStructGEP(ctx_type, typed_ctx, 1));
        // Zero is not a live OresVM generation. Reject it before any
        // stateful host callback is invoked by source-compiled native AOT.
        auto* generation = b.CreateLoad(i64,
            b.CreateStructGEP(ctx_type, typed_ctx, 2), "tenant.generation");
        auto* data = b.CreateLoad(native_ptr, b.CreateStructGEP(ctx_type, typed_ctx, 3));
        auto* load_fn = b.CreateLoad(native_ptr, b.CreateStructGEP(ctx_type, typed_ctx, 4));
        auto* store_fn = b.CreateLoad(native_ptr, b.CreateStructGEP(ctx_type, typed_ctx, 5));
        auto* compatible = b.CreateAnd(
            b.CreateAnd(b.CreateICmpEQ(version, llvm::ConstantInt::get(i32, ORES_ISOLATE_ABI_VERSION)),
                        b.CreateAnd(
                            b.CreateICmpEQ(slots, llvm::ConstantInt::get(i32, ORES_ISOLATE_I64_SLOTS)),
                            b.CreateICmpNE(generation, llvm::ConstantInt::get(i64, 0)))),
            b.CreateAnd(b.CreateIsNotNull(data),
                b.CreateAnd(b.CreateIsNotNull(load_fn), b.CreateIsNotNull(store_fn))));
        b.CreateCondBr(compatible, read, bad_context);
        b.SetInsertPoint(read);
        auto* old_slot = b.CreateAlloca(i64, nullptr, "tenant.old");
        auto* load_type = llvm::FunctionType::get(i32, {native_ptr, i32, native_ptr}, false);
        // LLVM 14-17 typed pointers require an actual function pointer type;
        // LLVM 18+ opaque pointers naturally collapse this to the same ptr.
        auto* load_callee = b.CreateBitCast(load_fn, load_type->getPointerTo());
        auto* load_ok = b.CreateCall(load_type, load_callee,
            {data, llvm::ConstantInt::get(i32, 0), b.CreateBitCast(old_slot, native_ptr)});
        b.CreateCondBr(b.CreateICmpEQ(load_ok, llvm::ConstantInt::get(i32, 1)),
                       execute, bad_load);
        b.SetInsertPoint(execute);
        auto* old = b.CreateLoad(i64, old_slot);
        // In isolate-entry mode, lower the already-validated pure Oreslang AST
        // directly into the status-producing guest wrapper. Calling the
        // ordinary i64 function would use llvm.trap on signed overflow and
        // terminate the entire in-process OresVM, not just this tenant.
        // Each arithmetic operation branches to a recoverable ABI failure
        // before any state store. The ordinary function is internal-only.
        const auto& source_step = source.functions.front();
        const auto emit_checked_pure = [&](const auto& self,
                                           const Expression& expr) -> llvm::Value* {
            using K = Expression::Kind;
            switch (expr.kind) {
                case K::Integer:
                    return llvm::ConstantInt::getSigned(i64, expr.integer);
                case K::Variable:
                    if (expr.name == source_step.parameters[0].name) return old;
                    if (expr.name == source_step.parameters[1].name) return input;
                    throw std::logic_error("invalid isolate scalar parameter");
                case K::Negate:
                case K::Add:
                case K::Subtract:
                case K::Multiply: {
                    const bool negative = expr.kind == K::Negate;
                    auto* lhs = negative
                        ? static_cast<llvm::Value*>(llvm::ConstantInt::get(i64, 0))
                        : self(self, *expr.left);
                    auto* rhs = negative
                        ? self(self, *expr.left)
                        : self(self, *expr.right);
                    const auto op = (negative || expr.kind == K::Subtract)
                        ? llvm::Intrinsic::ssub_with_overflow
                        : (expr.kind == K::Multiply)
                            ? llvm::Intrinsic::smul_with_overflow
                            : llvm::Intrinsic::sadd_with_overflow;
                    auto* intrinsic = native_intrinsic(module, op, {i64});
                    auto* pair = b.CreateCall(intrinsic, {lhs, rhs},
                                               "isolate.arithmetic.checked");
                    auto* value = b.CreateExtractValue(pair, {0}, "isolate.arithmetic.value");
                    auto* overflow = b.CreateExtractValue(pair, {1}, "isolate.arithmetic.overflow");
                    auto* proceed = llvm::BasicBlock::Create(
                        context, "isolate.arithmetic.ok", wrapper);
                    b.CreateCondBr(overflow, bad_arithmetic, proceed);
                    b.SetInsertPoint(proceed);
                    return value;
                }
                default:
                    throw std::logic_error("unvalidated isolate expression");
            }
        };
        auto* next = emit_checked_pure(emit_checked_pure, *source_step.result);
        auto* store_type = llvm::FunctionType::get(i32, {native_ptr, i32, i64}, false);
        auto* store_callee = b.CreateBitCast(store_fn, store_type->getPointerTo());
        auto* saved = b.CreateCall(store_type, store_callee,
            {data, llvm::ConstantInt::get(i32, 0), next});
        b.CreateCondBr(b.CreateICmpEQ(saved, llvm::ConstantInt::get(i32, 1)),
                       success, bad_store);
        b.SetInsertPoint(success);
        b.CreateStore(next, out);
        b.CreateRet(llvm::ConstantInt::get(i32, 0));
        b.SetInsertPoint(bad_context);
        b.CreateRet(llvm::ConstantInt::get(i32, 1));
        b.SetInsertPoint(bad_load);
        b.CreateRet(llvm::ConstantInt::get(i32, 2));
        b.SetInsertPoint(bad_store);
        b.CreateRet(llvm::ConstantInt::get(i32, ORES_GUEST_STORE_DENIED));
        b.SetInsertPoint(bad_arithmetic);
        b.CreateRet(llvm::ConstantInt::get(i32, ORES_GUEST_OVERFLOW));
    }
    pending_cleanup_v1::finish(module);
    // Every function body exists now, so handlers can be bound to contained
    // copies of the functions they call.
    if (!actorPanicSites.empty()) {
        std::vector<llvm::Function*> handlers;
        for (const auto& site : actorPanicSites) handlers.push_back(site.first);
        const auto contained = actor_panic_v1::contain_callees(module, handlers);
        auto panic = module.getOrInsertFunction("oreslang_source_actor_panic",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false));
        for (auto& entry : actorPanicSites) {
            auto* handler = entry.first; // or a constructor: same first three arguments
            entry.second.finish(contained, panic, [&, handler](llvm::IRBuilder<>& b, llvm::Value* token) {
                b.CreateCall(actorScopedDrop,
                    {handler->getArg(0), handler->getArg(1), handler->getArg(2), token});
            });
            pending_cleanup_v1::isolate_turn(*handler);
        }
    }
    pending_cleanup_v1::report(module, !wasm32_target && !cortex_m_target);
    if (native_main && record_runtime) native_record_rounds_v1::release(module, record_facts);
    // A zero mask starts no writer, so such programs gain no runtime import.
    if (native_main && console_mask) drain_console_before_exits(module);

    /* Cortex-M admission above rejects caught throws/effects and only lowers
     * bounded synchronous scalar code. Mark every definition/declaration
     * nounwind so ARM EHABI does not synthesize __aeabi_unwind_cpp_pr0 for
     * ordinary non-leaf runtime calls in an otherwise no-libc image. */
    if (cortex_m_target) {
        for (auto& function : module.functions())
            function.addFnAttr(llvm::Attribute::NoUnwind);
    }
    if (!mcp_descriptor_payload.empty()) {
        // A bounded compiler-generated, public-only descriptor in a read-only
        // native section. Neither parser nor guest methods run at inspection.
        if (wasm32_target || cortex_m_target ||
            mcp_descriptor_payload.size() > 8192 ||
            mcp_descriptor_payload.find('\0') != std::string_view::npos ||
            mcp_descriptor_payload.find("atto.mcp.aot-descriptors.m1.v1") ==
                std::string_view::npos)
            throw std::runtime_error("invalid native MCP descriptor embedding");
        if (module.getNamedGlobal("__atto_mcp_descriptor_v1"))
            throw std::runtime_error("reserved MCP descriptor symbol collision");
        for (const auto& fn : source.functions)
            if (fn.name == "__atto_mcp_descriptor_v1")
                throw std::runtime_error("reserved MCP descriptor source name");
        auto* bytes = llvm::ConstantDataArray::getString(
            context, llvm::StringRef(mcp_descriptor_payload.data(),
                                     mcp_descriptor_payload.size()), true);
        auto* descriptor = new llvm::GlobalVariable(
            module, bytes->getType(), true, llvm::GlobalValue::ExternalLinkage,
            bytes, "__atto_mcp_descriptor_v1");
        descriptor->setSection(".atto.mcp.v1");
        descriptor->setAlignment(llvm::Align(1));
        // llvm.used survives --gc-sections, unlike llvm.compiler.used.
        llvm::appendToUsed(module, {descriptor});
    }
    std::string diagnostics;
    llvm::raw_string_ostream errors(diagnostics);
    if (llvm::verifyModule(module, &errors)) {
        errors.flush();
        throw std::runtime_error("invalid generated LLVM module: " + diagnostics);
    }
    // Only the compiler-minted direct scalar closure helper profile.
    // Ordinary modules, foreign ABI, task and ownership profiles are unchanged.
    if (!wasm32_target && !cortex_m_target && !tenant_vm_guest &&
        isolate_entry.empty() && !actor_region_v1 && !bounded_allocator_provider &&
        !coverage && !cfg_functions && source.functions.size()==2 &&
        source.classes.empty() && source.actors.empty() &&
        verified_scalar_promotion_v1::promote(module)) {
        std::string post_diagnostics;
        llvm::raw_string_ostream post_errors(post_diagnostics);
        if (llvm::verifyModule(module,&post_errors))
            throw std::runtime_error("invalid promoted closure scalar IR: "+post_errors.str());
    }
    if (cfg_functions) *cfg_functions = index_llvm_cfg_v1::functions(source, module);
    // LLVM knows C library functions by name, private or not: at -O2 it turned a
    // call of the program's own labs into the C one. A private function gets
    // another name, a public one keeps its name and its calls are marked. Last,
    // because earlier passes find functions by their symbol.
    for (auto& fn : module) {
        if (fn.isDeclaration() || !is_c_library_name(fn.getName().str())) continue;
        if (fn.hasInternalLinkage()) {
            fn.setName("atto." + fn.getName().str());
            continue;
        }
        for (auto* user : fn.users())
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                    call && call->getCalledOperand() == &fn)
                call->addFnAttr(llvm::Attribute::NoBuiltin);
    }
    std::string result;
    llvm::raw_string_ostream output(result);
    module.print(output, nullptr);
    output.flush();
    if (coverage) {
        probes.require_all();
        probes.remove();
        llvm::raw_string_ostream plain(coverage->plain);
        module.print(plain, nullptr);
        plain.flush();
    }
    return result;
}


std::string emit_verified_llvm_ir(const Program& source, bool wasm32_target,
                                  bool cortex_m_target, bool bounded_allocator_provider,
                                  const std::string& isolate_entry, bool actor_region_v1,
                                  const std::vector<CheckedSourceRoutineV1>& checked_routines,
                                  const std::vector<CheckedLogSiteV1>& checked_sites,
                                  bool tenant_vm_guest, const char* hosted_linux_triple,
                                  bool atto_scalar_actor_abi, bool print_strict_i64,
                                  std::string_view mcp_descriptor_payload) {
    return emit_verified_llvm_ir_impl(source, wasm32_target, cortex_m_target,
        bounded_allocator_provider, isolate_entry, actor_region_v1,
        checked_routines, checked_sites, tenant_vm_guest, {}, hosted_linux_triple, nullptr, atto_scalar_actor_abi, print_strict_i64,
        nullptr, mcp_descriptor_payload);
}

std::string emit_verified_scalar_cfg_v1(const Program& source, std::string_view text, std::string_view unit) {
    if (!index_cfg_receipt_budget_v1::quoted_unit_fits(unit))
        throw std::runtime_error("CFG receipt byte budget");
    // Reuse the existing closed-declaration gate; the actual body is obtained
    // from verified LLVM instructions, not the declaration facts.
    (void)index_facts_v1::declarations(source,text,unit,/*allow_public_cfg=*/true);
    std::string functions;
    (void)emit_verified_llvm_ir_impl(source,false,false,false,{},false,{},{},false,{},nullptr,&functions);
    if (functions.empty()) throw std::runtime_error("lowering did not reach CFG receipt hook");
    const auto digest=package_interface::sha256(std::vector<std::uint8_t>(text.begin(),text.end()));
    auto receipt = "{\"schema\":\"atto-index-scalar-cfg-v1\",\"producer\":\"atto-source.llvm\",\"unit\":"+
        index_facts_v1::json_unit(unit)+",\"source_sha256\":"+index_facts_v1::json_ascii(digest)+
        ",\"scope\":\"normal-flow-scalar-ssa\",\"functions\":["+functions+"]}";
    if (!index_cfg_receipt_budget_v1::body_fits(receipt.size()))
        throw std::runtime_error("CFG receipt byte budget");
    return receipt;
}

CoverageIr emit_coverage_ir_v1(std::string_view source, std::string_view unit,
                               std::string_view compiler_sha256) {
    if (!index_facts_v1::logical_unit(unit))
        throw std::runtime_error("invalid logical unit");
    auto program = parse_program(source);
    const auto ordinary = emit_verified_llvm_ir(program);
    const auto sites = coverage_v1::Planner(program, source).plan();
    CoverageLowering lowering{static_cast<std::uint32_t>(sites.size()), {}};
    CoverageIr out;
    out.ir = emit_verified_llvm_ir_impl(program, false, false, false, {}, false, {}, {}, false, {},
                                        nullptr, nullptr, false, false, &lowering);
    if (lowering.plain != ordinary)
        throw std::runtime_error("E_COVERAGE_INVENTORY: counters changed the program (compiler bug)");
    const auto digest = [](std::string_view text) {
        return package_interface::sha256(std::vector<std::uint8_t>(text.begin(), text.end()));
    };
    out.map = "{\"version\":1,\"build\":{\"source_tree\":\"sha256:" + digest(source) +
        "\",\"artifact_sha256\":\"" + digest(out.ir) + "\",\"compiler_sha256\":\"" +
        std::string(compiler_sha256) + "\",\"config_sha256\":\"" +
        digest("atto-coverage-config-v1;mode=full;backend=atto-source.llvm;target=native-llvm-ir;"
               "site-keys=checked-ordinal-v1;counter-abi=atto_cov_counters_v1") +
        "\",\"backend\":\"atto-source.llvm\",\"target\":\"native-llvm-ir\"},\"sites\":[";
    const auto file = index_facts_v1::json_unit(unit);
    bool first = true;
    for (const auto& site : sites) {
        if (!first) out.map += ',';
        first = false;
        out.map += "{\"semantic_id\":" + file.substr(0, file.size() - 1) + "::" + site.key +
            "\",\"kind\":\"" + site.kind + "\",\"symbol\":\"" + site.symbol + "\",\"file\":" + file +
            ",\"line\":" + std::to_string(site.line) + ",\"column\":" + std::to_string(site.column) + "}";
    }
    out.map += "]}\n";
    return out;
}

std::string emit_verified_scalar_namespace_consumer(
        std::string_view admitted_consumer_source,
        const std::vector<VerifiedScalarNamespaceBinding>& bindings) {
    // The host has already authenticated consumer bytes and interface pins.
    // The AST is admitted afresh; no provider implementation is loaded.
    if (admitted_consumer_source.size()>65536 || bindings.empty() || bindings.size()>32)
        throw std::runtime_error("restricted interface consumer inventory limit");
    auto program=parse_verified_namespace_source_unresolved(admitted_consumer_source);
    if (program.namespace_imports.size()!=bindings.size() ||
            !program.imports.empty() || !program.exports.empty() ||
            !program.module.empty() || !program.namespace_name.empty() ||
            !program.classes.empty() || !program.actors.empty() ||
            !program.sum_types.empty() || !program.contracts.empty() ||
            !program.conforms.empty() || !program.type_only_declarations.empty() ||
            !program.type_constraint_descriptors.empty() ||
            !program.generators.empty() || !program.cooperative_loops.empty() ||
            program.pointer_int_plan || !program.inverted_structs.empty() ||
            program.inverted_main || program.functions.size()!=1)
        throw std::runtime_error("restricted interface consumer requires standalone scalar main");
    auto& main=program.functions.front();
    if (main.name!="main" || !main.exported || main.foreign_import ||
            main.returns_void || main.return_type!=ScalarType::I64 ||
            !main.parameters.empty() || !main.generic_parameters.empty() ||
            !main.locals.empty() || !main.statements.empty() ||
            !main.early_returns.empty() || main.scalar_while ||
            !main.source_tasks.empty() || !main.future_pipelines.empty() ||
            !main.actor_spawns.empty() || !main.actor_actions.empty() ||
            !main.actor_sends.empty() || !main.actor_stops.empty() ||
            !main.actor_field_writes.empty() || main.caught_throw_value ||
            !main.caught_throw_defers.empty() || main.has_declared_effects ||
            main.async_source_i64 || !main.c_export_u32_symbol.empty() ||
            !main.return_class.empty() || !main.return_sum.empty() || !main.result)
        throw std::runtime_error("restricted interface consumer requires pure i64 main expression");
    std::unordered_map<std::string,const VerifiedScalarNamespaceBinding*> aliases;
    std::unordered_set<std::string> used_aliases, symbols;
    std::unordered_set<const VerifiedScalarNamespaceBinding*> selected_bindings;
    std::map<std::string,std::string> symbol_owners;
    for (const auto& imp : program.namespace_imports) {
        const VerifiedScalarNamespaceBinding* selected=nullptr;
        for (const auto& b:bindings)
            if (b.interface.alias()==imp.package_selector) {
                if (selected) throw std::runtime_error("ambiguous interface selector");
                selected=&b;
            }
        if (!selected || !selected_bindings.insert(selected).second ||
                !aliases.emplace(imp.local_name,selected).second)
            throw std::runtime_error("unbound interface selector");
    }
    std::vector<Function> witnesses;
    auto bind_expression=[&](const auto& self,Expression& e,std::size_t depth)->void {
        if(depth>64)throw std::runtime_error("restricted interface expression depth");
        using K=Expression::Kind;
        if(e.kind==K::Integer)return;
        if(e.kind==K::Negate && e.left){self(self,*e.left,depth+1);return;}
        if((e.kind==K::Add||e.kind==K::Subtract||e.kind==K::Multiply)&&e.left&&e.right){
            self(self,*e.left,depth+1);self(self,*e.right,depth+1);return;
        }
        if(e.kind!=K::Call||!e.arguments.empty()||e.type_arguments_present||e.pipeline_stage)
            throw std::runtime_error("unsupported interface consumer expression");
        const auto dot=e.name.find('.');
        if(dot==std::string::npos)throw std::runtime_error("unqualified interface call");
        const auto alias=e.name.substr(0,dot);
        const auto found=aliases.find(alias);
        if(found==aliases.end())throw std::runtime_error("unknown interface alias");
        const auto& binding=*found->second;
        const auto imp=std::find_if(program.namespace_imports.begin(),program.namespace_imports.end(),
            [&](const auto& i){return i.local_name==alias;});
        const auto symbol=package_interface::stable_scalar_link_symbol(
            binding.interface,binding.slot,imp->namespace_name,binding.module,e.name.substr(dot+1));
        const auto owner=symbol_owners.emplace(symbol,alias);
        if(!owner.second && owner.first->second!=alias)
            throw std::runtime_error("duplicate logical interface slot");
        used_aliases.insert(alias);
        e.name=symbol;
        if(symbols.insert(symbol).second){
            // Signature witness for existing type and ownership passes only.
            // Its sentinel body never reaches LLVM code generation.
            Function signature;
            signature.name=symbol;signature.exported=true;
            signature.result=std::make_unique<Expression>();
            signature.result->kind=K::Integer;
            signature.result->integer=0;
            witnesses.push_back(std::move(signature));
        }
    };
    bind_expression(bind_expression,*main.result,0);
    if(used_aliases.size()!=aliases.size())
        throw std::runtime_error("unused interface binding");
    program.namespace_imports.clear();
    for(auto& witness:witnesses)program.functions.push_back(std::move(witness));
    resolve_and_validate_program(program);
    return emit_verified_llvm_ir_impl(program,false,false,false,{},false,{},{},false,symbols);
}


std::string emit_verified_scalar_namespace_provider(
        std::string_view admitted_provider_source,
        std::string_view expected_source_sha256,
        const VerifiedScalarNamespaceBinding& binding,
        std::string_view namespace_name,
        std::string_view function_name) {
    // Both pins are selected by the trusted host, not by provider source.
    if (admitted_provider_source.size()>65536 ||
        !package_interface::detail::sha_hex(std::string(expected_source_sha256)) ||
        package_interface::sha256(std::vector<std::uint8_t>(
            admitted_provider_source.begin(),admitted_provider_source.end()))!=expected_source_sha256)
        throw std::runtime_error("verified provider source digest mismatch");
    const auto symbol=package_interface::stable_scalar_link_symbol(
        binding.interface,binding.slot,namespace_name,binding.module,function_name);
    auto p=parse_unresolved_program(admitted_provider_source);
    if(p.module!=binding.module || !p.namespace_name.empty() ||
        !p.namespace_imports.empty() || !p.imports.empty() || !p.exports.empty() ||
        !p.classes.empty() || !p.actors.empty() || !p.sum_types.empty() ||
        !p.contracts.empty() || !p.conforms.empty() || !p.type_only_declarations.empty() ||
        !p.type_constraint_descriptors.empty() || !p.generators.empty() ||
        !p.cooperative_loops.empty() || p.pointer_int_plan || !p.inverted_structs.empty() ||
        p.inverted_main || p.functions.size()!=1)
        throw std::runtime_error("restricted provider module inventory mismatch");
    auto& fn=p.functions.front();
    if(fn.name!=function_name || fn.name=="main" || !fn.exported ||
        fn.foreign_import || fn.returns_void || fn.return_type!=ScalarType::I64 ||
        !fn.parameters.empty() || !fn.generic_parameters.empty() || !fn.locals.empty() ||
        !fn.statements.empty() || !fn.early_returns.empty() || fn.scalar_while ||
        !fn.source_tasks.empty() || !fn.future_pipelines.empty() ||
        !fn.actor_spawns.empty() || !fn.actor_actions.empty() || !fn.actor_sends.empty() ||
        !fn.actor_stops.empty() || !fn.actor_field_writes.empty() || fn.caught_throw_value ||
        !fn.caught_throw_defers.empty() || fn.has_declared_effects || fn.async_source_i64 ||
        !fn.c_export_u32_symbol.empty() || !fn.return_class.empty() ||
        !fn.return_sum.empty() || !fn.result || !native_trap_pure_integer(*fn.result))
        throw std::runtime_error("restricted provider must define one public pure i64 function");
    // Admit the source declaration before translating its compiler-owned
    // physical name. The same checked scalar ABI is used on both sides.
    resolve_and_validate_program(p);
    p.module.clear();
    p.functions.front().name=symbol;
    return emit_verified_llvm_ir(p);
}

} // namespace oreslang

