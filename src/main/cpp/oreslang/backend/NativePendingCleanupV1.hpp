#pragma once
// Runs pending `defer`s when an operation fails and nothing can handle it.
//
// Failed integer arithmetic is an ordinary guest error, and an unhandled one
// still runs every registered cleanup, innermost first, before the program
// fails (atto-spec defer-recover-unwind-v1). Ordinary lowering reports the
// failure with llvm.trap, which ends the process where it stands.
//
// No handler can exist above such a trap: `trap` recovers its operand's
// failures directly, and general catch is rejected before codegen. So no frame
// has to be unwound. Every frame that registered a cleanup is still live below
// the failing one, and its cleanups can run in place:
//
//  * Registering a defer links a stack-allocated node into a per-thread list.
//    The node points at an outlined copy of the cleanup and holds the values
//    that copy needs from its frame.
//  * An ordinary exit unlinks each node just before running its cleanup.
//  * A failing operation runs the list, then traps. A node is unlinked before
//    its cleanup runs, so a cleanup that fails cannot run twice, and the older
//    ones still run.
//
// Modules without defer are unchanged.
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"

#include "oreslang/backend/LlvmCompat.hpp"

namespace oreslang::pending_cleanup_v1 {

inline constexpr const char* kTop = "atto.cleanup.top";
inline constexpr const char* kRun = "atto.cleanup.run";
inline constexpr const char* kFailure = "atto.failed.operation";
inline constexpr const char* kThrown = "atto.thrown.error";
inline constexpr const char* kThrownText = "atto.thrown.text";

inline llvm::Type* pointer(llvm::LLVMContext& context) {
    return native_pointer_type(context, llvm::Type::getInt8Ty(context));
}

// The terminal edge of a failed guest operation. `finish` finds it again by
// its metadata; traps that guard the runtime itself are not marked.
inline llvm::CallInst* fail_operation(llvm::IRBuilder<>& builder) {
    auto* trap = builder.CreateCall(native_trap(*builder.GetInsertBlock()->getModule()));
    trap->setMetadata(kFailure, llvm::MDNode::get(builder.getContext(), {}));
    builder.CreateUnreachable();
    return trap;
}

// A source `throw! new Error(...)`. It ends like any failed operation, and
// carries its message for `report`. A message that is not a literal is a String
// handle, `text`: the call that prints it is placed by `report`.
inline void fail_throw(llvm::IRBuilder<>& builder, const std::string& message, llvm::Value* text) {
    auto& context = builder.getContext();
    if (text) {
        auto print = builder.GetInsertBlock()->getModule()->getOrInsertFunction("ores_string_report_uncaught",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {text->getType()}, false));
        builder.CreateCall(print, {text})->setMetadata(kThrownText, llvm::MDNode::get(context, {}));
    }
    fail_operation(builder)->setMetadata(kThrown,
        llvm::MDNode::get(context, {llvm::MDString::get(context, message)}));
}

inline llvm::GlobalVariable* top(llvm::Module& module, bool threads) {
    if (auto* existing = module.getNamedGlobal(kTop)) return existing;
    auto* type = llvm::cast<llvm::PointerType>(pointer(module.getContext()));
    return new llvm::GlobalVariable(module, type, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantPointerNull::get(type), kTop, nullptr,
        threads ? llvm::GlobalValue::GeneralDynamicTLSModel : llvm::GlobalValue::NotThreadLocal);
}

struct Node {
    llvm::Value* previous = nullptr;  // address of the link to the older node
};

// Registers one cleanup at the builder's position. `lower` emits its body with
// the given builder; it may use any value of the registering function.
template <typename Lower>
Node link(llvm::IRBuilder<>& builder, bool threads, const Lower& lower) {
    auto& context = builder.getContext();
    auto* owner = builder.GetInsertBlock()->getParent();
    auto* module = owner->getParent();
    auto* ptr = pointer(context);
    auto* body_type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptr}, false);
    auto* body = llvm::Function::Create(body_type, llvm::GlobalValue::InternalLinkage,
        owner->getName() + ".cleanup", *module);
    auto* load = llvm::BasicBlock::Create(context, "entry", body);
    llvm::IRBuilder<> outlined(load);
    lower(outlined, *body);
    outlined.CreateRetVoid();

    // Values of the registering frame that the copy uses, in first-use order.
    std::vector<llvm::Value*> captured;
    std::unordered_map<llvm::Value*, unsigned> index;
    const auto foreign = [&](llvm::Value* value) {
        if (auto* instruction = llvm::dyn_cast<llvm::Instruction>(value))
            return instruction->getFunction() != body;
        if (auto* argument = llvm::dyn_cast<llvm::Argument>(value))
            return argument->getParent() != body;
        if (auto* block = llvm::dyn_cast<llvm::BasicBlock>(value))
            if (block->getParent() != body)
                throw std::runtime_error("deferred cleanup branches into its frame");
        return false;
    };
    for (auto& block : *body)
        for (auto& instruction : block)
            for (auto& operand : instruction.operands())
                if (foreign(operand.get()) && index.emplace(operand.get(), captured.size()).second)
                    captured.push_back(operand.get());
    std::vector<llvm::Type*> fields{ptr, ptr};
    for (auto* value : captured) fields.push_back(value->getType());
    auto* type = llvm::StructType::get(context, fields);

    llvm::IRBuilder<> reads(load, load->begin());
    auto* self = reads.CreateBitCast(body->getArg(0), native_pointer_type(context, type));
    std::vector<llvm::Value*> loaded;
    for (unsigned i = 0; i < captured.size(); ++i)
        loaded.push_back(reads.CreateLoad(fields[i + 2], reads.CreateStructGEP(type, self, i + 2)));
    for (auto& block : *body)
        for (auto& instruction : block)
            for (auto& operand : instruction.operands())
                if (const auto found = index.find(operand.get()); found != index.end())
                    operand.set(loaded[found->second]);

    llvm::IRBuilder<> slots(&owner->getEntryBlock(), owner->getEntryBlock().begin());
    auto* node = slots.CreateAlloca(type, nullptr, "cleanup.node");
    auto* head = top(*module, threads);
    Node result{builder.CreateStructGEP(type, node, 0, "cleanup.previous")};
    builder.CreateStore(builder.CreateLoad(ptr, head), result.previous);
    builder.CreateStore(builder.CreateBitCast(body, ptr), builder.CreateStructGEP(type, node, 1));
    for (unsigned i = 0; i < captured.size(); ++i)
        builder.CreateStore(captured[i], builder.CreateStructGEP(type, node, i + 2));
    builder.CreateStore(builder.CreateBitCast(node, ptr), head);
    return result;
}

// Unlinks the newest node: its cleanup is about to run on the ordinary path.
inline void unlink(llvm::IRBuilder<>& builder, const Node& node) {
    auto* head = builder.GetInsertBlock()->getModule()->getNamedGlobal(kTop);
    builder.CreateStore(builder.CreateLoad(pointer(builder.getContext()), node.previous), head);
}

// Gives every return except `ordinary` the list its function was entered with.
// The status exits of owning functions leave without running their defers.
inline void restore_on_other_returns(llvm::Function& function, llvm::BasicBlock* ordinary) {
    auto* head = function.getParent()->getNamedGlobal(kTop);
    std::vector<llvm::ReturnInst*> returns;
    for (auto& block : function)
        if (&block != ordinary && native_block_has_terminator(&block))
            if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&block.back())) returns.push_back(ret);
    if (!head || returns.empty()) return;
    auto& entry = function.getEntryBlock();
    auto* saved = llvm::IRBuilder<>(&entry, entry.getFirstInsertionPt())
        .CreateLoad(pointer(function.getContext()), head, "cleanup.entry");
    for (auto* ret : returns) llvm::IRBuilder<>(ret).CreateStore(saved, head);
}

inline llvm::Function* runner(llvm::Module& module, llvm::GlobalVariable* head) {
    auto& context = module.getContext();
    auto* ptr = pointer(context);
    auto* nothing = llvm::Type::getVoidTy(context);
    auto* body_type = llvm::FunctionType::get(nothing, {ptr}, false);
    auto* link_type = llvm::StructType::get(context, {ptr, ptr});
    auto* run = llvm::Function::Create(llvm::FunctionType::get(nothing, false),
        llvm::GlobalValue::InternalLinkage, kRun, module);
    run->addFnAttr(llvm::Attribute::Cold);
    run->addFnAttr(llvm::Attribute::NoInline);
    auto* entry = llvm::BasicBlock::Create(context, "entry", run);
    auto* next = llvm::BasicBlock::Create(context, "next", run);
    auto* call = llvm::BasicBlock::Create(context, "call", run);
    auto* done = llvm::BasicBlock::Create(context, "done", run);
    llvm::IRBuilder<> b(entry);
    b.CreateBr(next);
    b.SetInsertPoint(next);
    auto* node = b.CreateLoad(ptr, head, "node");
    b.CreateCondBr(b.CreateIsNull(node), done, call);
    b.SetInsertPoint(call);
    auto* typed = b.CreateBitCast(node, native_pointer_type(context, link_type));
    b.CreateStore(b.CreateLoad(ptr, b.CreateStructGEP(link_type, typed, 0)), head);
    auto* body = b.CreateLoad(ptr, b.CreateStructGEP(link_type, typed, 1));
    b.CreateCall(body_type, b.CreateBitCast(body, native_pointer_type(context, body_type)), {node});
    b.CreateBr(next);
    b.SetInsertPoint(done);
    b.CreateRetVoid();
    return run;
}

// Makes every failed operation run the pending cleanups first. Call once, when
// all bodies exist and before traps are rewritten or decorated.
inline void finish(llvm::Module& module) {
    std::vector<llvm::CallInst*> failures;
    for (auto& function : module)
        for (auto& block : function)
            for (auto& instruction : block)
                if (instruction.getMetadata(kFailure)) {
                    instruction.setMetadata(kFailure, nullptr);
                    failures.push_back(llvm::cast<llvm::CallInst>(&instruction));
                }
    auto* head = module.getNamedGlobal(kTop);
    if (!head) return;
    auto* run = runner(module, head);
    for (auto* trap : failures) llvm::IRBuilder<>(trap).CreateCall(run);
}

// Writes the message of each uncaught throw to stderr, after its cleanups and
// just before the trap. Call once every contained copy exists: those copies
// return to the supervisor instead of trapping, so they report nothing here.
inline void report(llvm::Module& module, bool host) {
    std::vector<llvm::CallInst*> thrown, texts;
    for (auto& function : module)
        for (auto& block : function)
            for (auto& instruction : block) {
                if (instruction.getMetadata(kThrown))
                    thrown.push_back(llvm::cast<llvm::CallInst>(&instruction));
                if (instruction.getMetadata(kThrownText))
                    texts.push_back(llvm::cast<llvm::CallInst>(&instruction));
            }
    for (auto* print : texts) {
        llvm::Instruction* trap = print;
        while (trap && !trap->getMetadata(kThrown)) trap = trap->getNextNode();
        print->setMetadata(kThrownText, nullptr);
        if (trap) trap->setMetadata(kThrown, nullptr);
        if (trap && host) print->moveBefore(*trap->getParent(), trap->getIterator());
        else print->eraseFromParent();
    }
    for (auto* trap : thrown) {
        if (!trap->getMetadata(kThrown)) continue; // printed from its String
        const auto* note = llvm::cast<llvm::MDString>(trap->getMetadata(kThrown)->getOperand(0).get());
        const std::string text = "uncaught Error: " + note->getString().str() + "\n";
        trap->setMetadata(kThrown, nullptr);
        if (!host) continue;
        llvm::IRBuilder<> b(trap);
        auto* bytes = native_global_string_ptr(b, text, "atto.thrown.message");
        auto* size = b.getInt64Ty();
        auto write = module.getOrInsertFunction("write",
            llvm::FunctionType::get(size, {b.getInt32Ty(), bytes->getType(), size}, false));
        b.CreateCall(write, {b.getInt32(2), bytes, llvm::ConstantInt::get(size, text.size())});
    }
}

// A handler's turn may run on a thread that is inside other guest code. That
// code's cleanups are not the actor's: hide them for the turn.
inline void isolate_turn(llvm::Function& handler) {
    auto* head = handler.getParent()->getNamedGlobal(kTop);
    if (!head) return;
    std::vector<llvm::ReturnInst*> returns;
    for (auto& block : handler)
        if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&block.back())) returns.push_back(ret);
    auto& entry = handler.getEntryBlock();
    llvm::IRBuilder<> b(&entry, entry.getFirstInsertionPt());
    auto* ptr = pointer(handler.getContext());
    auto* saved = b.CreateLoad(ptr, head, "cleanup.outside");
    b.CreateStore(llvm::Constant::getNullValue(ptr), head);
    for (auto* ret : returns) llvm::IRBuilder<>(ret).CreateStore(saved, head);
}

}  // namespace oreslang::pending_cleanup_v1
