#pragma once
// Opt-in closed i64 source profile. No ownership, imports, effects, recursive
// calls, host callbacks or general exception ABI. All failures are SSA status
// edges. The public output pointer is caller-owned, valid and aligned.
#include "oreslang/frontend/PrimitiveSpelling.hpp"
#include "oreslang/backend/LlvmCompat.hpp"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"
#include <charconv>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace oreslang::typed_overflow_v1 {
class Compiler {
    llvm::LLVMContext ctx;
    llvm::Module module{"atto-typed-overflow-v1",ctx};
    llvm::IRBuilder<> b{ctx};
    llvm::IntegerType* i64=llvm::Type::getInt64Ty(ctx);
    llvm::IntegerType* i32=llvm::Type::getInt32Ty(ctx);
    llvm::StructType* pair=llvm::StructType::get(ctx,{i64,i32});
    std::vector<std::string_view> tokens;
    std::size_t at=0;
    std::unordered_map<std::string,llvm::Function*> helpers;
    std::unordered_map<std::string,llvm::Value*> params;
    llvm::Function* fn=nullptr;
    llvm::BasicBlock* failure=nullptr;
    llvm::PHINode* status=nullptr;
    llvm::Function* entry=nullptr;
    bool has_region=false;
    unsigned count=0;
    static bool digit(char c){return c>='0'&&c<='9';}
    static bool alpha(char c){return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||c=='_';}
    static bool word(char c){return alpha(c)||digit(c);}
    [[noreturn]] void reject(const char* reason) const {
        throw std::runtime_error(std::string("E_TYPED_OVERFLOW_V1: ")+reason+" at token "+std::to_string(at));
    }
    void lex(std::string_view src) {
        if(src.size()>16384)reject("source budget");
        for(std::size_t i=0;i<src.size();) {
            if(src[i]==' '||src[i]=='\n'||src[i]=='\r'||src[i]=='\t'){++i;continue;}
            const auto start=i;
            if(alpha(src[i])){while(i<src.size()&&word(src[i]))++i;}
            else if(digit(src[i])){while(i<src.size()&&digit(src[i]))++i;}
            else if(std::string_view("(){};,:.+-*/").find(src[i])!=std::string_view::npos)++i;
            else reject("unsupported token");
            if(tokens.size()>=4096)reject("token budget");
            tokens.push_back(oreslang::frontend::canonical_primitive(src.substr(start,i-start)));
        }
    }
    std::string_view peek()const{return at<tokens.size()?tokens[at]:std::string_view{};}
    bool eat(std::string_view s){if(peek()!=s)return false;++at;return true;}
    void need(std::string_view s){if(!eat(s))reject("unexpected token");}
    std::string name(){
        const auto s=peek();
        if(s.empty()||!alpha(s.front())||s=="pub"||s=="fnc"||s=="int"||s=="return"||s=="throw"||
           s=="try"||s=="catch"||s=="finally"||s=="if"||s=="else"||s=="fi"||
           s=="is"||s=="type"||s=="ArithmeticOverflowError"||s=="Error"||
           s=="true"||s=="false"||s=="main")reject("invalid name");
        ++at;return std::string(s);
    }
    std::int64_t literal(bool negative){
        const auto t=peek();if(t.empty()||!digit(t.front()))reject("expected literal");
        std::string s=negative?"-":"";s+=t;
        std::int64_t result=0;
        auto parsed=std::from_chars(s.data(),s.data()+s.size(),result);
        if(parsed.ec!=std::errc{}||parsed.ptr!=s.data()+s.size())reject("literal range");
        ++at;return result;
    }
    llvm::ConstantInt* number(std::int64_t v){return llvm::ConstantInt::getSigned(i64,v);}
    llvm::ConstantInt* code(unsigned v){return llvm::ConstantInt::get(i32,v);}
    void finish(llvm::Value* value,llvm::Value* rc){
        auto* a=b.CreateInsertValue(llvm::ConstantAggregateZero::get(pair),value,{0});
        b.CreateRet(b.CreateInsertValue(a,rc,{1}));
    }
    void guard(llvm::Value* bad,llvm::Value* rc){
        auto* origin=b.GetInsertBlock();
        auto* ok=llvm::BasicBlock::Create(ctx,"checked.ok",fn);
        b.CreateCondBr(bad,failure,ok);
        status->addIncoming(rc,origin);
        b.SetInsertPoint(ok);
    }
    llvm::Value* arithmetic(char op,llvm::Value* a,llvm::Value* rhs){
        if(op=='/'){
            auto* zero=b.CreateICmpEQ(rhs,number(0));
            guard(zero,code(2));
            auto* overflow=b.CreateAnd(b.CreateICmpEQ(a,number(std::numeric_limits<std::int64_t>::min())),
                b.CreateICmpEQ(rhs,number(-1)));
            guard(overflow,code(1));
            // Also safe under IRBuilder constant folding of unreachable arms.
            auto* safe=b.CreateSelect(b.CreateOr(zero,overflow),number(1),rhs);
            return b.CreateSDiv(a,safe,"checked.div");
        }
        auto id=op=='+'?llvm::Intrinsic::sadd_with_overflow:
            op=='-'?llvm::Intrinsic::ssub_with_overflow:llvm::Intrinsic::smul_with_overflow;
        auto* result=b.CreateCall(native_intrinsic(module,id,{i64}),{a,rhs});
        auto* value=b.CreateExtractValue(result,{0});
        guard(b.CreateExtractValue(result,{1}),code(1));
        return value;
    }
    llvm::Value* primary(unsigned depth){
        if(depth>32)reject("expression depth");
        if(eat("-")){
            if(!peek().empty()&&digit(peek().front()))return number(literal(true));
            return arithmetic('-',number(0),primary(depth+1));
        }
        if(eat("(")){auto* v=expr(depth+1);need(")");return v;}
        if(!peek().empty()&&digit(peek().front()))return number(literal(false));
        auto n=name();
        if(n=="Integer"&&eat(".")){
            if(params.count(n)||helpers.count(n))reject("Integer is shadowed");
            need("div_trunc");need("(");
            auto* a=expr(depth+1);need(",");auto* rhs=expr(depth+1);need(")");
            return arithmetic('/',a,rhs);
        }
        if(eat("(")){
            if(params.count(n))reject("call shadowed by parameter");
            auto it=helpers.find(n);if(it==helpers.end())reject("unknown/forward/recursive callee");
            auto* target=it->second;
            std::vector<llvm::Value*> args;
            if(!eat(")")){
                do {
                    if(args.size()>=4)reject("argument budget");
                    args.push_back(expr(depth+1));
                }while(eat(","));
                need(")");
            }
            if(args.size()!=target->arg_size())reject("call arity");
            auto* result=b.CreateCall(target,args);
            auto* rc=b.CreateExtractValue(result,{1});
            guard(b.CreateICmpNE(rc,code(0)),rc);
            return b.CreateExtractValue(result,{0});
        }
        auto it=params.find(n);if(it==params.end())reject("unbound scalar");
        return it->second;
    }
    llvm::Value* product(unsigned depth){
        auto* a=primary(depth);
        while(peek()=="*"||peek()=="/"){
            if(eat("/"))throw std::runtime_error("E_INT_DIVISION: '/' on two ints gives a double, "
                "which this profile does not have; whole-number division is Integer.div_trunc(a, b)");
            ++at;
            auto* rhs=primary(depth);a=arithmetic('*',a,rhs);
        }
        return a;
    }
    llvm::Value* expr(unsigned depth=0){
        auto* a=product(depth);
        while(peek()=="+"||peek()=="-"){
            const char op=peek().front();++at;
            auto* rhs=product(depth);a=arithmetic(op,a,rhs);
        }
        return a;
    }
    void function(){
        if(entry||++count>16)reject("entry must be last; function budget");
        const bool pub=eat("pub");need("fnc");
        const bool main=eat("main");
        auto n=main?std::string("main"):name();
        if(pub!=main||helpers.count(n))reject("visibility or duplicate");
        need("(");
        std::vector<std::string> names;
        if(!eat(")")){
            do{
                if(names.size()>=4)reject("parameter budget");
                std::string param;
                if(eat("int"))param=name();else{param=name();need(":");need("int");}
                for(const auto& old:names)if(old==param)reject("duplicate parameter");
                names.push_back(param);
            }while(eat(","));
            need(")");
        }
        if(main&&!names.empty())reject("entry arity");
        need(":");need("int");need("{");
        std::vector<llvm::Type*> types(names.size(),i64);
        fn=llvm::Function::Create(llvm::FunctionType::get(pair,types,false),
            llvm::Function::InternalLinkage,"atto.recovery.fn."+std::to_string(count),module);
        auto* start=llvm::BasicBlock::Create(ctx,"entry",fn);
        failure=llvm::BasicBlock::Create(ctx,"checked.failure",fn);
        b.SetInsertPoint(failure);status=b.CreatePHI(i32,0,"error.status");
        b.SetInsertPoint(start);params.clear();
        for(std::size_t i=0;i<names.size();++i)params.emplace(names[i],fn->getArg(static_cast<unsigned>(i)));
        const bool caught=eat("try");if(caught)need("{");
        need("return");auto* value=expr();need(";");
        std::int64_t fallback=0;
        if(caught){
            has_region=true;
            need("}");need("catch");need("(");auto binding=name();need(")");
            if(params.count(binding))reject("catch shadow");
            need("{");need("if");need(binding);need("is");need("type");need("ArithmeticOverflowError");
            need("{");need("return");const bool neg=eat("-");fallback=literal(neg);need(";");need("}");
            need("else");need("{");need("throw");need(binding);
            need(";");need("}");eat("fi");need("}");need("finally");need("{");need("}");
        }
        need("}");
        finish(value,code(0));
        b.SetInsertPoint(failure);
        if(status->getNumIncomingValues()==0){
            status->eraseFromParent();b.CreateUnreachable();
        }else if(caught){
            auto* handler=llvm::BasicBlock::Create(ctx,"overflow.recover",fn);
            auto* propagate=llvm::BasicBlock::Create(ctx,"error.propagate",fn);
            b.CreateCondBr(b.CreateICmpEQ(status,code(1)),handler,propagate);
            b.SetInsertPoint(handler);finish(number(fallback),code(0));
            b.SetInsertPoint(propagate);finish(number(0),status);
        }else finish(number(0),status);
        if(main)entry=fn;else helpers.emplace(std::move(n),fn);
    }
public:
    explicit Compiler(std::string_view source){lex(source);}
    std::string compile(){
        while(at<tokens.size())function();
        if(!entry||!has_region)reject("missing entry or typed region");
        // Match the existing linked scalar host ABI. This closed profile
        // ignores the four input slots; only publishes output on status zero.
        auto* ptr=native_pointer_type(ctx,i64);
        auto* wrapper=llvm::Function::Create(llvm::FunctionType::get(i32,{i64,i64,i64,i64,ptr},false),
            llvm::Function::ExternalLinkage,"oreslang_scalar_entry",module);
        b.SetInsertPoint(llvm::BasicBlock::Create(ctx,"entry",wrapper));
        auto* result=b.CreateCall(entry);
        auto* rc=b.CreateExtractValue(result,{1});
        auto* publish=llvm::BasicBlock::Create(ctx,"publish",wrapper);
        auto* denied=llvm::BasicBlock::Create(ctx,"propagate",wrapper);
        b.CreateCondBr(b.CreateICmpEQ(rc,code(0)),publish,denied);
        b.SetInsertPoint(publish);b.CreateStore(b.CreateExtractValue(result,{0}),wrapper->getArg(4));b.CreateRet(rc);
        b.SetInsertPoint(denied);b.CreateRet(rc);
        if(llvm::verifyModule(module,nullptr))reject("LLVM verifier rejected module");
        std::string out;llvm::raw_string_ostream stream(out);module.print(stream,nullptr);stream.flush();return out;
    }
};
inline std::string compile(std::string_view source){return Compiler(source).compile();}
} // namespace oreslang::typed_overflow_v1
