#pragma once
// Restricted native closure scalar-slot promotion: validate actual IR first.
// LLVM's mem2reg is the transformation; this check supplies a deliberately
// stronger single-definition, dominating-store, address-free precondition.
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"

namespace oreslang::verified_scalar_promotion_v1 {
inline bool promote(llvm::Module& module) {
    auto* main=module.getFunction("__oreslang_guest_main");
    auto* helper=module.getFunction("$atto_leading_scalar$0");
    if(!main||!helper||main->isDeclaration()||helper->isDeclaration()||
       !helper->hasLocalLinkage()||main->arg_size()!=0||
       !main->getReturnType()->isIntegerTy(64)||!helper->getReturnType()->isIntegerTy(64)||
       helper->arg_size()>16)return false;
    for(const auto& arg:helper->args())if(!arg.getType()->isIntegerTy(64))return false;
    struct Plan { llvm::Function* function; llvm::SmallVector<llvm::AllocaInst*,32> slots; };
    Plan plans[2]{{main,{}},{helper,{}}};
    // Preflight both functions before any mutation. Unknown effects or
    // uninitialized slots leave the existing backend output unchanged.
    for(auto& plan:plans){
        auto& f=*plan.function;
        if(f.size()>128)return false;
        llvm::DominatorTree dom(f);
        std::size_t instructions=0;
        for(auto& block:f)for(auto& inst:block){
            if(++instructions>4096)return false;
            if(auto* a=llvm::dyn_cast<llvm::AllocaInst>(&inst)){
                if(&block!=&f.getEntryBlock()||!a->getAllocatedType()->isIntegerTy(64)||
                   a->isArrayAllocation()||!llvm::isAllocaPromotable(a)||plan.slots.size()>=128)
                    return false;
                llvm::StoreInst* definition=nullptr;
                for(auto* user:a->users()){
                    if(auto* store=llvm::dyn_cast<llvm::StoreInst>(user)){
                        if(store->getPointerOperand()!=a||definition||store->isVolatile()||store->isAtomic())return false;
                        definition=store;
                    }else if(auto* load=llvm::dyn_cast<llvm::LoadInst>(user)){
                        if(load->getPointerOperand()!=a||load->isVolatile()||load->isAtomic())return false;
                    }else return false;
                }
                if(!definition)return false;
                for(auto* user:a->users())if(auto* load=llvm::dyn_cast<llvm::LoadInst>(user))
                    if(!dom.dominates(definition,load))return false;
                plan.slots.push_back(a);
            }else if(auto* load=llvm::dyn_cast<llvm::LoadInst>(&inst)){
                if(!llvm::isa<llvm::AllocaInst>(load->getPointerOperand()))return false;
            }else if(auto* store=llvm::dyn_cast<llvm::StoreInst>(&inst)){
                if(!llvm::isa<llvm::AllocaInst>(store->getPointerOperand()))return false;
            }else if(llvm::isa<llvm::CallBase>(inst)){
                // Direct calls to the internal helper and LLVM's pure
                // arithmetic/trap intrinsics are the only exceptions.
                auto* call=llvm::dyn_cast<llvm::CallInst>(&inst);
                if(!call||!call->getCalledFunction())return false;
                auto* target=call->getCalledFunction();
                if(!target->isIntrinsic()&&(target!=helper||&f==helper))return false;
                if(target->isIntrinsic()){
                    switch(target->getIntrinsicID()){
                    case llvm::Intrinsic::sadd_with_overflow:
                    case llvm::Intrinsic::ssub_with_overflow:
                    case llvm::Intrinsic::smul_with_overflow:
                    case llvm::Intrinsic::trap: break;
                    default:return false;
                    }
                }
            }else if(inst.mayReadOrWriteMemory())return false;
        }
    }
    for(auto& plan:plans){
        llvm::DominatorTree dom(*plan.function);
        llvm::PromoteMemToReg(plan.slots,dom);
    }
    return true;
}
} // namespace oreslang::verified_scalar_promotion_v1
