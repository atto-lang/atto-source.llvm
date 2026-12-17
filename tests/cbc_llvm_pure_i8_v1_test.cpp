#include "oreslang/backend/CbcLlvmPureI8V1.hpp"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include <iostream>
using namespace oreslang::cbc_v1;
int main(){
    llvm::LLVMContext ctx;
    llvm::Module module("cbc",ctx);
    auto* i8=llvm::Type::getInt8Ty(ctx);
    auto* type=llvm::FunctionType::get(i8,{i8},false);
    auto make=[&](const char* name,int mode){
        auto* f=llvm::Function::Create(type,llvm::GlobalValue::InternalLinkage,name,module);
        auto* bb=llvm::BasicBlock::Create(ctx,"entry",f);
        llvm::IRBuilder<> builder(bb);
        auto* x=f->getArg(0);
        llvm::Value* v=x;
        if(mode==1||mode==2||mode==3){
            auto* add=llvm::BinaryOperator::CreateAdd(x,llvm::ConstantInt::get(i8,mode==2?1:0));
            builder.Insert(add);
            if(mode==3)add->setHasNoSignedWrap(true);
            v=add;
        }else if(mode==4)v=llvm::PoisonValue::get(i8);
        else if(mode==5)v=llvm::ConstantInt::get(i8,42);
        else if(mode==6)v=builder.CreateXor(x,llvm::ConstantInt::get(i8,1));
        builder.CreateRet(v);
        return f;
    };
    auto* id=make("id",0);auto* zero=make("zero",1);
    if(!validatesPureI8(*id,*zero)||!validatesPureI8(*zero,*id))return 1;
    for(int mode=2;mode<=6;++mode)if(validatesPureI8(*id,*make("bad",mode)))return 2;
    // Even identical overflowing LLVM expressions are outside this proof slice.
    auto* overflow=make("overflow",2);
    if(validatesPureI8(*overflow,*overflow))return 3;
    std::cout<<"CBC_LLVM_PURE_I8_HOST_PASS 2 positive / 6 negative pairs\n";
}
