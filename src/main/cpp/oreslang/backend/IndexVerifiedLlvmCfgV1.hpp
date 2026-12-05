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
#include <string_view>
#include <utility>
#include <vector>
namespace oreslang::index_llvm_cfg_v1 {
inline void need(bool p) { if (!p) throw std::runtime_error("unsupported verified LLVM scalar CFG"); }
inline std::string join(const std::vector<std::string>& xs) {
    std::string out; for (const auto& x:xs) { if (!out.empty()) out+=","; out+=x; } return out;
}
inline std::string q(std::string_view s) { return index_facts_v1::json_ascii(s); }
struct Path {
    std::map<const llvm::Value*,unsigned> values;
    std::map<const llvm::Value*,unsigned> slots;
    std::map<const llvm::Value*,unsigned> booleans;
};
struct Projection {
    const std::map<const llvm::Function*,std::string>& names;
    std::set<const llvm::BasicBlock*> visited;
    std::vector<std::string> blocks;
    std::vector<std::string> ops;
    unsigned next=0;
    unsigned work=0;

    explicit Projection(const std::map<const llvm::Function*,std::string>& names) : names(names) {}

    unsigned emit(std::string_view op,std::string extra,std::string_view type="int") {
        need(next<4096);
        const auto id=next++;
        ops.push_back("{\"id\":"+std::to_string(id)+",\"type\":"+q(type)+",\"op\":"+q(op)+extra+"}");
        return id;
    }
    unsigned value(const Path& path,const llvm::Value* v) {
        need(v&&v->getType()->isIntegerTy(64));
        if (auto* c=llvm::dyn_cast<llvm::ConstantInt>(v))
            return emit("ConstantI64",",\"integer\":"+q(std::to_string(c->getSExtValue())));
        auto it=path.values.find(v); need(it!=path.values.end()); return it->second;
    }
    static bool trap_block(const llvm::BasicBlock* b,const llvm::BasicBlock* pred) {
        if (b->size()!=2 || b->getSinglePredecessor()!=pred) return false;
        auto* call=llvm::dyn_cast<llvm::CallInst>(&b->front());
        return call&&call->arg_empty()&&call->getCalledFunction()&&
            call->getCalledFunction()->getIntrinsicID()==llvm::Intrinsic::trap&&
            llvm::isa<llvm::UnreachableInst>(b->back());
    }
    static std::string block_name(std::size_t index) {
        return index==0 ? "entry" : "b"+std::to_string(index);
    }
    static std::string edge(std::size_t index) {
        return "{\"target\":"+q(block_name(index))+",\"args\":[]}";
    }
    void finish(std::size_t index,const std::string& term) {
        blocks[index]="{\"id\":"+q(block_name(index))+",\"params\":[],\"ops\":["+join(ops)+"],\"term\":"+term+"}";
        ops.clear();
    }
    static std::string operands(unsigned left,unsigned right) {
        return ",\"left\":"+std::to_string(left)+",\"right\":"+std::to_string(right);
    }
    void comparison(Path& path,const llvm::ICmpInst& cmp) {
        // Native Boolean lowering may use zext i1 -> i64 followed by != 0.
        // Only recognize that exact round trip. The widened value itself
        // remains unavailable to integer operations in this projection.
        const auto* widened=llvm::dyn_cast<llvm::ZExtInst>(cmp.getOperand(0));
        const auto* zero=llvm::dyn_cast<llvm::ConstantInt>(cmp.getOperand(1));
        if (cmp.getPredicate()==llvm::CmpInst::ICMP_NE && widened && zero && zero->isZero() &&
            widened->getType()->isIntegerTy(64) && widened->getSrcTy()->isIntegerTy(1)) {
            auto found=path.booleans.find(widened->getOperand(0));
            need(found!=path.booleans.end());
            path.booleans[&cmp]=found->second;
            return;
        }
        std::string_view op;
        switch(cmp.getPredicate()) {
            case llvm::CmpInst::ICMP_EQ: op="EqualI64"; break;
            case llvm::CmpInst::ICMP_NE: op="NotEqualI64"; break;
            case llvm::CmpInst::ICMP_SLT: op="LessThanI64"; break;
            case llvm::CmpInst::ICMP_SLE: op="LessThanOrEqualI64"; break;
            case llvm::CmpInst::ICMP_SGT: op="GreaterThanI64"; break;
            case llvm::CmpInst::ICMP_SGE: op="GreaterThanOrEqualI64"; break;
            default: need(false);
        }
        const auto left=value(path,cmp.getOperand(0));
        const auto right=value(path,cmp.getOperand(1));
        path.booleans[&cmp]=emit(op,operands(left,right),"bool");
    }
    unsigned return_slot(const Path& path,const llvm::BasicBlock* exit) {
        // Native code shares a return snapshot epilogue between returning
        // branches. Resolve its sole load against this incoming path only.
        // Any computation, join with further control flow or cleanup effect
        // remains outside the projection.
        need(++work<=16384 && exit->size()==2);
        const auto* load=llvm::dyn_cast<llvm::LoadInst>(&exit->front());
        const auto* ret=llvm::dyn_cast<llvm::ReturnInst>(&exit->back());
        need(load && ret && ret->getReturnValue()==load && load->getType()->isIntegerTy(64) &&
            !load->isVolatile() && !load->isAtomic());
        auto slot=path.slots.find(load->getPointerOperand());
        need(slot!=path.slots.end() && slot->second!=~0u);
        visited.insert(exit);
        return slot->second;
    }
    void walk(const llvm::BasicBlock* b,Path path,std::size_t index) {
        for (;;) {
            need(visited.insert(b).second&&visited.size()<=128);
            const llvm::BasicBlock* proceed=nullptr;
            for (auto it=b->begin();it!=b->end();) {
                need(++work<=16384);
                const llvm::Instruction* ins=&*it++;
                if (auto* a=llvm::dyn_cast<llvm::AllocaInst>(ins)) {
                    need(a->getAllocatedType()->isIntegerTy(64)&&!a->isArrayAllocation()&&!a->isUsedWithInAlloca());
                    need(path.slots.emplace(a,~0u).second);
                } else if (auto* s=llvm::dyn_cast<llvm::StoreInst>(ins)) {
                    auto slot=path.slots.find(s->getPointerOperand());
                    need(!s->isVolatile()&&!s->isAtomic()&&slot!=path.slots.end());
                    slot->second=value(path,s->getValueOperand());
                } else if (auto* l=llvm::dyn_cast<llvm::LoadInst>(ins)) {
                    auto slot=path.slots.find(l->getPointerOperand());
                    need(!l->isVolatile()&&!l->isAtomic()&&l->getType()->isIntegerTy(64)&&slot!=path.slots.end()&&slot->second!=~0u);
                    path.values[l]=slot->second;
                } else if (auto* cmp=llvm::dyn_cast<llvm::ICmpInst>(ins)) {
                    comparison(path,*cmp);
                } else if (auto* widened=llvm::dyn_cast<llvm::ZExtInst>(ins)) {
                    need(widened->getType()->isIntegerTy(64)&&widened->getSrcTy()->isIntegerTy(1)&&
                        path.booleans.count(widened->getOperand(0)));
                } else if (auto* call=llvm::dyn_cast<llvm::CallInst>(ins)) {
                    const auto* callee=call->getCalledFunction(); need(callee&&!call->hasOperandBundles());
                    auto target=names.find(callee);
                    if (target!=names.end()) {
                        need(call->getType()->isIntegerTy(64)&&call->arg_size()==callee->arg_size());
                        std::vector<std::string> args;
                        for (const auto& a:call->args()) args.push_back(std::to_string(value(path,a.get())));
                        path.values[call]=emit("Call",",\"target\":"+q(target->second)+",\"args\":["+join(args)+"]");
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
                        const auto left=value(path,call->getArgOperand(0));
                        const auto right=value(path,call->getArgOperand(1));
                        path.values[result]=emit(op,operands(left,right));
                    }
                } else if (auto* r=llvm::dyn_cast<llvm::ReturnInst>(ins)) {
                    const auto id=value(path,r->getReturnValue());
                    finish(index,"{\"op\":\"return\",\"value\":"+std::to_string(id)+"}");
                    return;
                } else if (auto* branch=llvm::dyn_cast<llvm::BranchInst>(ins)) {
                    if (branch->isUnconditional()) {
                        const auto id=return_slot(path,branch->getSuccessor(0));
                        finish(index,"{\"op\":\"return\",\"value\":"+std::to_string(id)+"}");
                        return;
                    }
                    unsigned condition_id=0;
                    if (const auto* constant=llvm::dyn_cast<llvm::ConstantInt>(branch->getCondition())) {
                        need(constant->getType()->isIntegerTy(1));
                        condition_id=emit("ConstantBool",constant->isZero()?",\"boolean\":false":",\"boolean\":true","bool");
                    } else {
                        const auto condition=path.booleans.find(branch->getCondition());
                        need(condition!=path.booleans.end());
                        condition_id=condition->second;
                    }
                    const auto* yes=branch->getSuccessor(0);
                    const auto* no=branch->getSuccessor(1);
                    need(yes!=no && yes->getSinglePredecessor()==b && no->getSinglePredecessor()==b);
                    const auto yes_index=blocks.size();
                    const auto no_index=yes_index+1;
                    blocks.resize(no_index+1);
                    finish(index,"{\"op\":\"branch\",\"condition\":"+std::to_string(condition_id)+
                        ",\"yes\":"+edge(yes_index)+",\"no\":"+edge(no_index)+"}");
                    walk(yes,path,yes_index);
                    walk(no,std::move(path),no_index);
                    return;
                } else need(false);
            }
            need(proceed); b=proceed;
        }
    }
    std::string run(const llvm::Function& f,const std::string& name) {
        need(!f.isDeclaration()&&f.getReturnType()->isIntegerTy(64)&&!f.isVarArg()&&f.arg_size()<=16&&f.size()<=128);
        Path path;
        std::vector<std::string> params;
        unsigned i=0;
        for (const auto& a:f.args()) {
            need(a.getType()->isIntegerTy(64));
            path.values[&a]=emit("Argument",",\"integer\":"+q(std::to_string(i++)));
            params.push_back(q("int"));
        }
        blocks.resize(1);
        walk(&f.getEntryBlock(),std::move(path),0);
        for (const auto& b:f) {
            // Terminal source branches leave empty unreachable merge blocks.
            need(visited.count(&b)||(llvm::pred_empty(&b)&&b.size()==1&&llvm::isa<llvm::UnreachableInst>(b.front())));
        }
        return "{\"name\":"+q(name)+",\"ret\":\"int\",\"entry\":\"entry\",\"params\":["+join(params)+"],\"blocks\":["+join(blocks)+"]}";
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
        Projection p(names);
        out.push_back(p.run(*f,names.at(f)));
    }
    auto result=join(out);need(result.size()<=1000000);return result;
}
} // namespace oreslang::index_llvm_cfg_v1
