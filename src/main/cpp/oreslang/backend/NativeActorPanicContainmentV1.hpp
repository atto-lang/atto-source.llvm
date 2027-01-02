#pragma once
// Per-actor containment of checked-arithmetic panics in native actor handlers.
//
// Ordinary lowering reports a checked failure with llvm.trap, which kills the
// OS process and therefore every sibling actor. A handler has a better exit:
// the runtime can fail one turn, seal one actor and tell its supervisor.
//
//  * A trap in the handler becomes: drop the live actor-owned temporaries in
//    LIFO order, call oreslang_source_actor_panic(), return.
//  * A trap in a called function needs a way back to the handler. Functions
//    without cleanup obligations get a private clone that returns
//    {value, panicked}; every call in the handler and in the clones checks it.
//    The original stays unchanged for callers outside a handler.
//
// Nothing is unwound behind the compiler's back: there is no longjmp and no
// frame is skipped. A callee that calls into the runtime (heap owners, arrays,
// actors, abort paths) or indirectly could hold something that needs releasing,
// so it is not cloned and a panic inside it still traps the process.
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/Cloning.h"

#include "oreslang/backend/NativePendingCleanupV1.hpp"

namespace oreslang::actor_panic_v1 {

inline bool is_trap(const llvm::Instruction& instruction) {
    const auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
    const auto* callee = call ? call->getCalledFunction() : nullptr;
    return callee && callee->getIntrinsicID() == llvm::Intrinsic::trap &&
        call->getNextNode() && llvm::isa<llvm::UnreachableInst>(call->getNextNode());
}

// Collects a handler's calls together with the temporaries that are live there.
class HandlerSites {
public:
    // Call after each lowering step: calls not seen before happen while exactly
    // `live` is owned by the handler.
    void note(llvm::Function& handler, const std::vector<llvm::Value*>& live) {
        for (auto& block : handler)
            for (auto& instruction : block)
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction))
                    if (seen_.insert(call).second) sites_.push_back({call, live});
    }
    // Emits the scoped drop of one temporary.
    template <typename Drop>
    void finish(const std::unordered_map<llvm::Function*, llvm::Function*>& contained,
                llvm::FunctionCallee panic, const Drop& drop);

private:
    struct Site { llvm::CallInst* call; std::vector<llvm::Value*> live; };
    std::vector<Site> sites_;
    std::unordered_set<llvm::CallInst*> seen_;
};

namespace detail {

// Blocks ending in a trap are implicitly cold; blocks that return are not.
inline void mark_unlikely(llvm::BasicBlock* block) {
    llvm::MDBuilder metadata(block->getContext());
    for (auto* before : llvm::predecessors(block)) {
        auto* branch = before->getTerminator();
        if (branch->getNumSuccessors() != 2) continue;
        const bool first = branch->getSuccessor(0) == block;
        branch->setMetadata(llvm::LLVMContext::MD_prof,
            metadata.createBranchWeights(first ? 1 : 1048575, first ? 1048575 : 1));
    }
}

inline llvm::Type* result_type(llvm::Function& source) {
    auto* panicked = llvm::Type::getInt1Ty(source.getContext());
    if (source.getReturnType()->isVoidTy()) return panicked;
    return llvm::StructType::get(source.getContext(), {source.getReturnType(), panicked});
}

// True when no path through the body can own anything that a panic must
// release, given the set of callees already believed to qualify.
inline bool obligation_free(const llvm::Function& function,
                            const std::unordered_set<llvm::Function*>& candidates) {
    for (const auto& block : function)
        for (const auto& instruction : block) {
            const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            if (!call) continue;
            auto* callee = call->getCalledFunction();
            if (!callee || !llvm::isa<llvm::CallInst>(call) || call->isMustTailCall() ||
                call->hasOperandBundles())
                return false;
            // Running the pending cleanups before a failure owns nothing.
            if (!callee->isIntrinsic() && !candidates.count(callee) &&
                callee->getName() != pending_cleanup_v1::kRun) return false;
        }
    return true;
}

// `return f(x)`, directly or through the return snapshot slot. Forwarding the
// callee's {value, panicked} unchanged keeps the call in tail position.
inline bool returns_call_unchanged(llvm::CallInst& call) {
    auto* next = call.getNextNode();
    if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(next))
        return call.getType()->isVoidTy() ? !ret->getReturnValue()
                                          : ret->getReturnValue() == &call;
    auto* store = llvm::dyn_cast<llvm::StoreInst>(next);
    if (!store || store->getValueOperand() != &call ||
        !llvm::isa<llvm::AllocaInst>(store->getPointerOperand()))
        return false;
    auto* branch = store->getNextNode();
    if (!branch->isTerminator() || branch->getNumSuccessors() != 1)
        return false;
    auto* load = llvm::dyn_cast<llvm::LoadInst>(&branch->getSuccessor(0)->front());
    auto* ret = load ? llvm::dyn_cast<llvm::ReturnInst>(load->getNextNode()) : nullptr;
    return ret && load->getPointerOperand() == store->getPointerOperand() &&
        ret->getReturnValue() == load;
}

inline void erase_from(llvm::Instruction* first) {
    auto* block = first->getParent();
    if (auto* last = block->empty() ? nullptr : &block->back(); last && last->isTerminator())
        for (unsigned i = 0; i < last->getNumSuccessors(); ++i)
            last->getSuccessor(i)->removePredecessor(block);
    while (true) {
        auto* last = &block->back();
        const bool done = last == first;
        last->eraseFromParent();
        if (done) return;
    }
}

inline llvm::CallInst* call_contained(llvm::IRBuilder<>& builder, llvm::CallInst& call,
                                      llvm::Function& target) {
    std::vector<llvm::Value*> arguments(call.arg_begin(), call.arg_end());
    auto* replacement = builder.CreateCall(&target, arguments);
    replacement->setCallingConv(target.getCallingConv());
    // Parameter attributes can carry ABI meaning; result attributes described
    // the old result type.
    std::vector<llvm::AttributeSet> parameters;
    for (unsigned i = 0; i < call.arg_size(); ++i)
        parameters.push_back(call.getAttributes().getParamAttrs(i));
    replacement->setAttributes(llvm::AttributeList::get(call.getContext(),
        call.getAttributes().getFnAttrs(), llvm::AttributeSet(), parameters));
    return replacement;
}

// Replaces `call` by the contained callee and branches to a new block when it
// panicked. Returns that (empty) block.
inline llvm::BasicBlock* check_call(llvm::CallInst& call, llvm::Function& target) {
    auto* block = call.getParent();
    auto* function = block->getParent();
    auto* proceed = block->splitBasicBlock(std::next(call.getIterator()), "call.ok");
    auto* panicked = llvm::BasicBlock::Create(call.getContext(), "call.panicked", function, proceed);
    block->back().eraseFromParent();
    llvm::IRBuilder<> builder(block);
    auto* result = call_contained(builder, call, target);
    if (call.getType()->isVoidTy()) {
        builder.CreateCondBr(result, panicked, proceed);
    } else {
        auto* value = builder.CreateExtractValue(result, {0}, "call.value");
        builder.CreateCondBr(builder.CreateExtractValue(result, {1}, "call.panic"),
                             panicked, proceed);
        call.replaceAllUsesWith(value);
    }
    call.eraseFromParent();
    return panicked;
}

inline void return_panicked(llvm::BasicBlock* block, llvm::Type* result) {
    mark_unlikely(block);
    llvm::IRBuilder<> builder(block);
    auto* yes = builder.getTrue();
    if (auto* pair = llvm::dyn_cast<llvm::StructType>(result))
        builder.CreateRet(llvm::ConstantStruct::get(pair,
            {llvm::Constant::getNullValue(pair->getElementType(0)), yes}));
    else
        builder.CreateRet(yes);
}

inline void rewrite_clone(llvm::Function& clone,
                          const std::unordered_map<llvm::Function*, llvm::Function*>& contained) {
    auto* result = clone.getReturnType();
    std::vector<llvm::CallInst*> traps, calls;
    for (auto& block : clone)
        for (auto& instruction : block) {
            auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
            if (!call) continue;
            if (is_trap(*call)) traps.push_back(call);
            else if (contained.count(call->getCalledFunction())) calls.push_back(call);
        }
    for (auto* trap : traps) {
        auto* block = trap->getParent();
        erase_from(trap);
        return_panicked(block, result);
    }
    for (auto* call : calls) {
        auto& target = *contained.at(call->getCalledFunction());
        if (target.getReturnType() == result && returns_call_unchanged(*call)) {
            auto* block = call->getParent();
            llvm::IRBuilder<> builder(call);
            auto* forwarded = call_contained(builder, *call, target);
            erase_from(call);
            llvm::IRBuilder<>(block).CreateRet(forwarded);
        } else {
            return_panicked(check_call(*call, target), result);
        }
    }
    std::vector<llvm::ReturnInst*> returns;
    for (auto& block : clone)
        if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&block.back()))
            if (!ret->getReturnValue() || ret->getReturnValue()->getType() != result)
                returns.push_back(ret);
    for (auto* ret : returns) {
        llvm::IRBuilder<> builder(ret);
        if (auto* value = ret->getReturnValue()) {
            auto* pair = builder.CreateInsertValue(llvm::Constant::getNullValue(result), value, {0});
            builder.CreateRet(pair);
        } else {
            builder.CreateRet(builder.getFalse());
        }
        ret->eraseFromParent();
    }
}

}  // namespace detail

// Clones every obligation-free function that can panic and is reachable from
// `roots`. The result maps each original to its contained clone.
inline std::unordered_map<llvm::Function*, llvm::Function*> contain_callees(
        llvm::Module& module, const std::vector<llvm::Function*>& roots) {
    // Module order everywhere below, so output is deterministic.
    std::vector<llvm::Function*> defined;
    for (auto& function : module)
        if (!function.isDeclaration() && !function.isVarArg()) defined.push_back(&function);
    std::unordered_set<llvm::Function*> eligible(defined.begin(), defined.end());
    for (auto* root : roots) eligible.erase(root);
    for (bool changed = true; changed;) {
        changed = false;
        for (auto* function : defined)
            if (eligible.count(function) && !detail::obligation_free(*function, eligible)) {
                eligible.erase(function);
                changed = true;
            }
    }
    const auto any_call = [](llvm::Function& function, const auto& predicate) {
        for (auto& block : function)
            for (auto& instruction : block)
                if (auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction))
                    if (predicate(*call)) return true;
        return false;
    };
    std::unordered_set<llvm::Function*> panics, reachable(roots.begin(), roots.end());
    for (bool changed = true; changed;) {
        changed = false;
        for (auto* function : defined) {
            if (eligible.count(function) && !panics.count(function) &&
                any_call(*function, [&](llvm::CallInst& call) {
                    return is_trap(call) || panics.count(call.getCalledFunction()) != 0;
                }))
                changed = panics.insert(function).second;
            if (reachable.count(function))
                any_call(*function, [&](llvm::CallInst& call) {
                    if (eligible.count(call.getCalledFunction()))
                        changed |= reachable.insert(call.getCalledFunction()).second;
                    return false;
                });
        }
    }
    std::unordered_map<llvm::Function*, llvm::Function*> contained;
    std::vector<llvm::Function*> clones;
    for (auto* function : defined) {
        if (!panics.count(function) || !reachable.count(function)) continue;
        auto* type = llvm::FunctionType::get(detail::result_type(*function),
            function->getFunctionType()->params(), false);
        auto* clone = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage,
            function->getName() + ".actor.contained", module);
        llvm::ValueToValueMapTy values;
        for (unsigned i = 0; i < function->arg_size(); ++i) {
            clone->getArg(i)->setName(function->getArg(i)->getName());
            values[function->getArg(i)] = clone->getArg(i);
        }
        llvm::SmallVector<llvm::ReturnInst*, 8> returns;
        llvm::CloneFunctionInto(clone, function, values,
            llvm::CloneFunctionChangeType::LocalChangesOnly, returns);
        clone->setLinkage(llvm::GlobalValue::InternalLinkage);
        clone->setVisibility(llvm::GlobalValue::DefaultVisibility);
        std::vector<llvm::AttributeSet> parameters;
        for (unsigned i = 0; i < function->arg_size(); ++i)
            parameters.push_back(function->getAttributes().getParamAttrs(i));
        clone->setAttributes(llvm::AttributeList::get(module.getContext(),
            function->getAttributes().getFnAttrs(), llvm::AttributeSet(), parameters));
        contained.emplace(function, clone);
        clones.push_back(clone);
    }
    for (auto* clone : clones) detail::rewrite_clone(*clone, contained);
    return contained;
}

template <typename Drop>
void HandlerSites::finish(
        const std::unordered_map<llvm::Function*, llvm::Function*>& contained,
        llvm::FunctionCallee panic, const Drop& drop) {
    for (const auto& site : sites_) {
        llvm::BasicBlock* failed = nullptr;
        if (is_trap(*site.call)) {
            failed = site.call->getParent();
            detail::erase_from(site.call);
        } else if (const auto target = contained.find(site.call->getCalledFunction());
                   target != contained.end()) {
            failed = detail::check_call(*site.call, *target->second);
        } else {
            continue;
        }
        detail::mark_unlikely(failed);
        llvm::IRBuilder<> builder(failed);
        for (auto owned = site.live.rbegin(); owned != site.live.rend(); ++owned)
            drop(builder, *owned);
        builder.CreateCall(panic);
        if (auto* result = failed->getParent()->getReturnType(); result->isVoidTy())
            builder.CreateRetVoid();
        else
            builder.CreateRet(llvm::Constant::getNullValue(result));
    }
    sites_.clear();
    seen_.clear();
}

}  // namespace oreslang::actor_panic_v1
