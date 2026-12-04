#pragma once
// Opt-in closed homogeneous i32 source profile. Bounded ASCII grammar;
// no imports, calls, effects, mutation, general AST conversion or i64 alias.
#include "oreslang/backend/CheckedI32Lowering.hpp"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <limits>

namespace oreslang::checked_i32_source {
class Compiler {
    llvm::LLVMContext context;
    llvm::Module module{"atto-checked-i32-source-v1",context};
    llvm::IRBuilder<> b{context};
    llvm::Function* fn=nullptr;
    std::vector<std::string_view> tokens;
    std::size_t at=0;
    std::unordered_map<std::string,llvm::Value*> locals;
    static constexpr std::int64_t min=-2147483648LL, max=2147483647LL;
    [[noreturn]] void reject(const char* detail) const {
        throw std::runtime_error(std::string("E_CHECKED_I32_SOURCE: ")+detail+" at token "+std::to_string(at));
    }
    static bool digit(char c) {return c>='0'&&c<='9';}
    static bool alpha(char c) {return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||c=='_';}
    static bool word(char c) {return alpha(c)||digit(c);}
    static bool space(char c) {return c==' '||c=='\t'||c=='\r'||c=='\n';}
    void lex(std::string_view s) {
        if(s.size()>65536) reject("source budget");
        for(std::size_t i=0;i<s.size();) {
            if(space(s[i])) {++i;continue;}
            const auto start=i;
            if(alpha(s[i])) {while(i<s.size()&&word(s[i]))++i;}
            else if(digit(s[i])) {while(i<s.size()&&digit(s[i]))++i;}
            else if(i+1<s.size()&&(s.substr(i,2)=="<="||s.substr(i,2)==">="||s.substr(i,2)=="&&"||s.substr(i,2)=="||")) i+=2;
            else if(std::string_view("(){};:=+-*<>").find(s[i])!=std::string_view::npos) ++i;
            else reject("unsupported token");
            if(tokens.size()==512) reject("token budget");
            tokens.push_back(s.substr(start,i-start));
        }
    }
    std::string_view peek() const {return at<tokens.size()?tokens[at]:std::string_view{};}
    bool take(std::string_view token) {if(peek()!=token)return false;++at;return true;}
    void need(std::string_view token) {if(!take(token))reject("unexpected token");}
    std::string name() {
        const auto t=peek();
        if(t.empty()||!alpha(t.front())||t=="pub"||t=="fnc"||t=="i32"||t=="int"||
           t=="const"||t=="return"||t=="do"||t=="if"||t=="then"||t=="else"||
           t=="fi"||t=="eq"||t=="neq"||t=="main") reject("invalid identifier");
        ++at;return std::string(t);
    }
    llvm::IntegerType* i32() {return llvm::Type::getInt32Ty(context);}
    llvm::Value* constant(std::int64_t v) {return llvm::ConstantInt::getSigned(i32(),v);}
    std::int64_t magnitude() {
        const auto t=peek();if(t.empty()||!digit(t.front()))reject("expected integer literal");
        std::int64_t v=0;
        for(char c:t) {
            if(!digit(c)||v>(2147483648LL-(c-'0'))/10)reject("integer literal out of range");
            v=v*10+c-'0';
        }
        ++at;return v;
    }
    llvm::Value* primary(unsigned depth) {
        if(depth>32)reject("expression depth");
        if(take("-")) {
            if(!peek().empty()&&digit(peek().front())) return constant(-magnitude());
            return emit_checked_i32_negate(b,module,primary(depth+1));
        }
        if(take("(")) {auto* v=expr(depth+1);need(")");return v;}
        if(!peek().empty()&&digit(peek().front())) {
            const auto v=magnitude();if(v>max)reject("integer literal out of range");return constant(v);
        }
        auto n=name();const auto found=locals.find(n);
        if(found==locals.end())reject("unbound name");
        return found->second;
    }
    llvm::Value* product(unsigned depth) {
        auto* a=primary(depth);
        while(take("*")) {auto* rhs=primary(depth);a=emit_checked_i32(b,module,CheckedI32Op::Multiply,a,rhs);}
        return a;
    }
    llvm::Value* expr(unsigned depth=0) {
        auto* a=product(depth);
        while(peek()=="+"||peek()=="-") {
            const bool add=take("+");if(!add)need("-");
            auto* rhs=product(depth);
            a=emit_checked_i32(b,module,add?CheckedI32Op::Add:CheckedI32Op::Subtract,a,rhs);
        }
        return a;
    }
    llvm::Value* comparison() {
        auto* a=expr();const auto op=peek();
        llvm::CmpInst::Predicate pred;
        if(op=="<")pred=llvm::CmpInst::ICMP_SLT;
        else if(op=="<=")pred=llvm::CmpInst::ICMP_SLE;
        else if(op==">")pred=llvm::CmpInst::ICMP_SGT;
        else if(op==">=")pred=llvm::CmpInst::ICMP_SGE;
        else if(op=="eq")pred=llvm::CmpInst::ICMP_EQ;
        else if(op=="neq")pred=llvm::CmpInst::ICMP_NE;
        else reject("expected signed comparison");
        ++at;auto* rhs=expr();return b.CreateICmp(pred,a,rhs);
    }
    // Evaluate RHS only through the selected edge. Use the actual post-
    // arithmetic insertion block for phi inputs, not the original RHS block.
    template<class Next>
    llvm::Value* lazy(llvm::Value* left,bool conjunction,Next next) {
        auto* origin=b.GetInsertBlock();
        auto* rhs=llvm::BasicBlock::Create(context,"logic.rhs",fn);
        auto* done=llvm::BasicBlock::Create(context,"logic.done",fn);
        if(conjunction)b.CreateCondBr(left,rhs,done);else b.CreateCondBr(left,done,rhs);
        b.SetInsertPoint(rhs);auto* value=next();
        auto* end=b.GetInsertBlock();b.CreateBr(done);b.SetInsertPoint(done);
        auto* phi=b.CreatePHI(llvm::Type::getInt1Ty(context),2,"logic.value");
        phi->addIncoming(llvm::ConstantInt::getBool(context,!conjunction),origin);
        phi->addIncoming(value,end);return phi;
    }
    llvm::Value* conjunction() {
        auto* a=comparison();
        while(take("&&"))a=lazy(a,true,[&]{return comparison();});
        return a;
    }
    llvm::Value* condition() {
        auto* a=conjunction();
        while(take("||"))a=lazy(a,false,[&]{return conjunction();});
        return a;
    }
    void terminal() {need("return");auto* v=expr();need(";");b.CreateRet(v);}
public:
    explicit Compiler(std::string_view s) {lex(s);}
    std::string compile() {
        need("pub");need("fnc");need("main");need("(");need("i32");auto param=name();
        need(")");need(":");need("i32");need("{");
        fn=llvm::Function::Create(llvm::FunctionType::get(i32(),{i32()},false),llvm::Function::ExternalLinkage,"main",module);
        b.SetInsertPoint(llvm::BasicBlock::Create(context,"entry",fn));
        locals.emplace(param,fn->getArg(0));
        while(take("const")) {
            need("i32");auto n=name();if(locals.count(n))reject("duplicate binding");
            need("=");auto* v=expr();need(";");locals.emplace(n,v);
        }
        if(take("do")) {
            need("if");auto* c=condition();need("then");
            auto* yes=llvm::BasicBlock::Create(context,"if.yes",fn);
            auto* no=llvm::BasicBlock::Create(context,"if.no",fn);
            b.CreateCondBr(c,yes,no);b.SetInsertPoint(yes);terminal();
            b.SetInsertPoint(no);
            if(take("else")) {terminal();need("fi");}
            else {need("fi");terminal();}
        } else terminal();
        need("}");if(at!=tokens.size())reject("trailing source");
        if(llvm::verifyModule(module,nullptr))reject("LLVM verification failed");
        std::string out;llvm::raw_string_ostream stream(out);module.print(stream,nullptr);stream.flush();return out;
    }
};
inline std::string compile(std::string_view s) {return Compiler(s).compile();}
} // namespace oreslang::checked_i32_source
