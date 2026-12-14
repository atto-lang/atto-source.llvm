#include "oreslang/backend/CheckedI32Lowering.hpp"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"
#include <iostream>
#include <stdexcept>

static void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
int main() {
    llvm::LLVMContext c;
    llvm::Module m("checked-i32-kernel", c);
    auto* i32=llvm::Type::getInt32Ty(c);
    auto* i64=llvm::Type::getInt64Ty(c);
    using oreslang::CheckedI32Op;
    for (auto op : {CheckedI32Op::Add, CheckedI32Op::Subtract, CheckedI32Op::Multiply}) {
        const char* name=op==CheckedI32Op::Add?"checked_add":op==CheckedI32Op::Subtract?"checked_sub":"checked_mul";
        auto* f=llvm::Function::Create(llvm::FunctionType::get(i32,{i32,i32},false),llvm::Function::ExternalLinkage,name,m);
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(c,"entry",f));
        auto* a=f->getArg(0);auto* rhs=f->getArg(1);
        b.CreateRet(oreslang::emit_checked_i32(b,m,op,a,rhs));
    }
    auto* f=llvm::Function::Create(llvm::FunctionType::get(i32,{i32},false),llvm::Function::ExternalLinkage,"checked_neg",m);
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(c,"entry",f));
    const auto rejected=[&](llvm::Value* a, llvm::Value* rhs, CheckedI32Op op) {
        auto before=b.GetInsertBlock()->size();
        bool denied=false;
        try { (void)oreslang::emit_checked_i32(b,m,op,a,rhs); } catch(const std::runtime_error&) {denied=true;}
        require(denied&&b.GetInsertBlock()->size()==before,"invalid lowering was not failure atomic");
    };
    rejected(f->getArg(0),llvm::ConstantInt::get(i64,1),CheckedI32Op::Add);
    rejected(nullptr,f->getArg(0),CheckedI32Op::Add);
    rejected(f->getArg(0),f->getArg(0),static_cast<CheckedI32Op>(99));
    b.CreateRet(oreslang::emit_checked_i32_negate(b,m,f->getArg(0)));
    rejected(f->getArg(0),f->getArg(0),CheckedI32Op::Add);
    require(!llvm::verifyModule(m,&llvm::errs()),"invalid emitted LLVM module");
    std::cerr<<"LLVM_I32_KERNEL_IR_PASS negative_controls=4\n";
    m.print(llvm::outs(),nullptr);
}
