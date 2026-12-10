#pragma once
#include "oreslang/backend/CbcScalarTranslationV1.hpp"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Verifier.h"
#include <unordered_map>

namespace oreslang::cbc_v1 {
// Actual LLVM Function -> bounded value model. This slice accepts only
// one-block, pure, attribute-free i8 functions and concrete i8 inputs.
// LLVM add/sub wrap; the checked model may be used only when neither
// function overflows on any input. No claims about poison inputs, calls,
// memory, CFGs, target lowering, or the current i64 production optimizer.
inline std::optional<Program> projectPureI8(const llvm::Function& f) {
    if (f.isDeclaration() || f.size()!=1 || f.arg_size()!=1 || f.isVarArg() ||
        f.getCallingConv()!=llvm::CallingConv::C || !f.getAttributes().isEmpty() ||
        f.hasMetadata() || !f.getReturnType()->isIntegerTy(8) ||
        !f.getArg(0)->getType()->isIntegerTy(8) || llvm::verifyFunction(f)) return std::nullopt;
    Program p{{},0};
    std::unordered_map<const llvm::Value*,int> registers{{f.getArg(0),0}};
    int next=1;
    auto operand=[&](const llvm::Value* v)->std::optional<int>{
        if(!v->getType()->isIntegerTy(8))return std::nullopt;
        const auto i=registers.find(v);
        if(i!=registers.end())return i->second;
        const auto* c=llvm::dyn_cast<llvm::ConstantInt>(v);
        if(!c||p.code.size()>=256)return std::nullopt;
        p.code.push_back({Op::constant,static_cast<int>(c->getSExtValue()),0});
        return next++;
    };
    for(const auto& inst:f.getEntryBlock()) {
        if(inst.hasMetadata())return std::nullopt;
        if(const auto* ret=llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
            auto r=operand(ret->getReturnValue());
            if(!r)return std::nullopt;
            p.result=static_cast<std::size_t>(*r);
            return valid(p)?std::optional<Program>(p):std::nullopt;
        }
        const auto* bin=llvm::dyn_cast<llvm::BinaryOperator>(&inst);
        if(!bin||!bin->getType()->isIntegerTy(8)||
           (bin->getOpcode()!=llvm::Instruction::Add&&bin->getOpcode()!=llvm::Instruction::Sub)||
           bin->hasNoSignedWrap()||bin->hasNoUnsignedWrap())return std::nullopt;
        auto a=operand(bin->getOperand(0)), b=operand(bin->getOperand(1));
        if(!a||!b||p.code.size()>=256)return std::nullopt;
        p.code.push_back({bin->getOpcode()==llvm::Instruction::Add?Op::add:Op::sub,*a,*b});
        registers.emplace(bin,next++);
    }
    return std::nullopt;
}
inline bool validatesPureI8(const llvm::Function& source,const llvm::Function& target) {
    const auto a=projectPureI8(source),b=projectPureI8(target);
    if(!a||!b)return false;
    for(int x=-128;x<=127;++x){
        const auto s=run(*a,x),t=run(*b,x);
        if(!s||!t||s->overflow||t->overflow||!equal(*s,*t))return false;
    }
    return true;
}
}
