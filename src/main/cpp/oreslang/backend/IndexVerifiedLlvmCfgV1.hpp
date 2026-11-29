#pragma once
// Host-only projection of verified LLVM instructions, NOT a second source parser.
#include "oreslang/frontend/AttoIndexDeclarationsV1.hpp"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Intrinsics.h"
#include <map>
#include <set>
#include <vector>
namespace oreslang::index_llvm_cfg_v1 {
inline void need(bool p) { if (!p) throw std::runtime_error("unsupported verified LLVM scalar CFG"); }
inline std::string join(const std::vector<std::string>& xs) {
    std::string out; for (const auto& x:xs) { if (!out.empty()) out+=","; out+=x; } return out;
}
inline std::string q(std::string_view s) { return index_facts_v1::json_ascii(s); }
struct Projection {
    const std::map<const llvm::Function*,std::string>& names;
    std::map<const llvm::Value*,unsigned> values;
    std::map<const llvm::Value*,unsigned> slots;
    std::vector<std::string> ops;
    unsigned next=0;
    unsigned emit(std::string op,std::string extra) {
        need(next<4096);
        const auto id=next++;
        ops.push_back("{\"id\":"+std::to_string(id)+",\"type\":\"int\",\"op\":"+q(op)+extra+"}");
        return id;
    }
    unsigned value(const llvm::Value* v) {
        need(v&&v->getType()->isIntegerTy(64));
        if (auto* c=llvm::dyn_cast<llvm::ConstantInt>(v))
            return emit("ConstantI64",",\"integer\":"+q(std::to_string(c->getSExtValue())));
        auto it=values.find(v); need(it!=values.end()); return it->second;
    }
    static bool trap_block(const llvm::BasicBlock* b,const llvm::BasicBlock* pred) {
        if (b->size()!=2 || b->getSinglePredecessor()!=pred) return false;
        auto* call=llvm::dyn_cast<llvm::CallInst>(&b->front());
        return call&&call->arg_empty()&&call->getCalledFunction()&&
            call->getCalledFunction()->getIntrinsicID()==llvm::Intrinsic::trap&&
            llvm::isa<llvm::UnreachableInst>(b->back());
    }
    std::string run(const llvm::Function& f,const std::string& name) {
        need(!f.isDeclaration()&&f.getReturnType()->isIntegerTy(64)&&!f.isVarArg()&&f.arg_size()<=16);
        std::vector<std::string> params;
        unsigned i=0;
        for (const auto& a:f.args()) {
            need(a.getType()->isIntegerTy(64));
            values[&a]=emit("Argument",",\"integer\":"+q(std::to_string(i++)));
            params.push_back(q("int"));
        }
        std::set<const llvm::BasicBlock*> visited;
        const llvm::BasicBlock* b=&f.getEntryBlock();
        std::string term;
        unsigned work=0;
        for (;;) {
            need(visited.insert(b).second&&visited.size()<=128);
            const llvm::BasicBlock* proceed=nullptr;
            for (auto it=b->begin();it!=b->end();) {
                need(++work<=16384);
                const llvm::Instruction* ins=&*it++;
                if (auto* a=llvm::dyn_cast<llvm::AllocaInst>(ins)) {
                    need(a->getAllocatedType()->isIntegerTy(64)&&!a->isArrayAllocation()&&!a->isUsedWithInAlloca());
                    need(slots.emplace(a,~0u).second);
                } else if (auto* s=llvm::dyn_cast<llvm::StoreInst>(ins)) {
                    auto slot=slots.find(s->getPointerOperand());
                    need(!s->isVolatile()&&!s->isAtomic()&&slot!=slots.end());
                    slot->second=value(s->getValueOperand());
                } else if (auto* l=llvm::dyn_cast<llvm::LoadInst>(ins)) {
                    auto slot=slots.find(l->getPointerOperand());
                    need(!l->isVolatile()&&!l->isAtomic()&&l->getType()->isIntegerTy(64)&&slot!=slots.end()&&slot->second!=~0u);
                    values[l]=slot->second;
                } else if (auto* call=llvm::dyn_cast<llvm::CallInst>(ins)) {
                    const auto* callee=call->getCalledFunction(); need(callee&&!call->hasOperandBundles());
                    auto target=names.find(callee);
                    if (target!=names.end()) {
                        need(call->getType()->isIntegerTy(64)&&call->arg_size()==callee->arg_size());
                        std::vector<std::string> args;
                        for (const auto& a:call->args()) args.push_back(std::to_string(value(a.get())));
                        values[call]=emit("Call",",\"target\":"+q(target->second)+",\"args\":["+join(args)+"]");
                    } else {
                        std::string op;
                        switch(callee->getIntrinsicID()) {
                            case llvm::Intrinsic::sadd_with_overflow: op="CheckedAdd";break;
                            case llvm::Intrinsic::ssub_with_overflow: op="CheckedSubtract";break;
                            case llvm::Intrinsic::smul_with_overflow: op="CheckedMultiply";break;
                            default: need(false);
                        }
                        need(call->arg_size()==2&&call->hasNUses(2)&&it!=b->end());
                        auto* result=llvm::dyn_cast<llvm::ExtractValueInst>(&*it++);
                        need(result&&result->getAggregateOperand()==call&&result->getNumIndices()==1&&result->getIndices()[0]==0&&it!=b->end());
                        auto* overflow=llvm::dyn_cast<llvm::ExtractValueInst>(&*it++);
                        need(overflow&&overflow->getAggregateOperand()==call&&overflow->getNumIndices()==1&&overflow->getIndices()[0]==1&&overflow->hasOneUse()&&it!=b->end());
                        auto* branch=llvm::dyn_cast<llvm::BranchInst>(&*it++);
                        need(branch&&branch->isConditional()&&branch->getCondition()==overflow&&it==b->end());
                        const auto* fail=branch->getSuccessor(0);proceed=branch->getSuccessor(1);
                        need(fail!=proceed&&trap_block(fail,b)&&visited.insert(fail).second&&proceed->getSinglePredecessor()==b);
                        const auto left=value(call->getArgOperand(0)); const auto right=value(call->getArgOperand(1));
                        values[result]=emit(op,",\"left\":"+std::to_string(left)+",\"right\":"+std::to_string(right));
                    }
                } else if (auto* r=llvm::dyn_cast<llvm::ReturnInst>(ins)) {
                    const auto id=value(r->getReturnValue());
                    term="{\"op\":\"return\",\"value\":"+std::to_string(id)+"}";
                    need(it==b->end());
                } else need(false);
            }
            if (!term.empty()) { need(!proceed); break; }
            need(proceed); b=proceed;
        }
        need(visited.size()==f.size());
        return "{\"name\":"+q(name)+",\"ret\":\"int\",\"entry\":\"entry\",\"params\":["+join(params)+"],\"blocks\":[{\"id\":\"entry\",\"params\":[],\"ops\":["+join(ops)+"],\"term\":"+term+"}]}";
    }
};
inline std::string functions(const Program& source,const llvm::Module& module) {
    need(source.functions.size()>0&&source.functions.size()<=64&&module.global_empty());
    std::map<const llvm::Function*,std::string> names;
    std::vector<const llvm::Function*> ordered;
    std::set<std::string> unique;
    for (const auto& f:source.functions) {
        need(index_facts_v1::ascii_identifier(f.name)&&unique.insert(f.name).second&&
             !f.returns_void&&f.return_type==ScalarType::I64&&f.parameters.size()<=16);
        for (const auto& a:f.parameters) need(a.scalar_type==ScalarType::I64&&a.mode==Parameter::Mode::Value);
        const auto* actual=module.getFunction(f.name=="main"?"__oreslang_guest_main":f.name);
        need(actual&&actual->arg_size()==f.parameters.size());
        names.emplace(actual,f.name); ordered.push_back(actual);
    }
    need(unique.count("main")==1);
    for (const auto& f:module)
        need(f.isDeclaration()||f.getName()=="main"||names.count(&f));
    std::vector<std::string> out;
    for (auto* f:ordered) {
        Projection p{names,{},{},{},0};
        out.push_back(p.run(*f,names.at(f)));
    }
    auto result=join(out);need(result.size()<=1000000);return result;
}
} // namespace oreslang::index_llvm_cfg_v1
