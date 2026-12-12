#pragma once
// Opt-in closed homogeneous i32 source profile. Bounded ASCII grammar;
// no imports, calls, effects, mutation, general AST conversion or i64 alias.
#include "oreslang/backend/CheckedI32Lowering.hpp"
#include "oreslang/backend/CheckedI32Scale.hpp"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <limits>
#include <optional>
#include <algorithm>
#include <array>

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
    struct Interval {std::int64_t lo=min,hi=max;};
    using Env=std::unordered_map<std::string,Interval>;
    using Path=std::optional<Env>;
    struct Scalar {llvm::Value* ir;Interval r;std::string name;};
    struct Predicate {llvm::Value* ir;Path yes,no;};
    bool static_profile;
    bool optimize_scale;
    Path active=Env{};
    static Interval hull(Interval a,Interval b) {return {std::min(a.lo,b.lo),std::max(a.hi,b.hi)};}
    static Path join(Path a,const Path& b) {
        if(!a)return b;
        if(!b)return a;
        for(auto& item:*a)item.second=hull(item.second,b->at(item.first));
        return a;
    }
    Interval checked(std::int64_t lo,std::int64_t hi) const {
        if(!static_profile||!active)return {};
        if(lo<min||hi>max||lo>hi)throw std::runtime_error("E_CHECKED_I32_UNPROVEN");
        return {lo,hi};
    }
    // Only called for already admitted source operands owned by this builder.
    // Preserve a terminal overflow edge even if range analysis is defective.
    llvm::Value* guarded_scale(llvm::Value* operand,const CheckedI32Scale& scale) {
        auto* lower=llvm::ConstantInt::getSigned(i32(),scale.lo);
        auto* upper=llvm::ConstantInt::getSigned(i32(),scale.hi);
        auto* outside=b.CreateOr(b.CreateICmpSLT(operand,lower),b.CreateICmpSGT(operand,upper));
        auto* bad=llvm::BasicBlock::Create(context,"scale.trap",fn);
        auto* good=llvm::BasicBlock::Create(context,"scale.valid",fn);
        b.CreateCondBr(outside,bad,good);
        b.SetInsertPoint(bad);b.CreateCall(native_trap(module));b.CreateUnreachable();
        b.SetInsertPoint(good);
        // No nsw/nuw poison flags: the explicit guard is the runtime contract.
        auto* shifted=scale.shift==0?operand:b.CreateShl(operand,llvm::ConstantInt::get(i32(),scale.shift),"scale.result");
        // Signed admission covers the final product, not an intermediate shift.
        // Plain modular negation is intentional; do not add nsw/nuw.
        return scale.negative?b.CreateNeg(shifted,"scale.negated"):shifted;
    }
    Scalar arithmetic(CheckedI32Op op,Scalar a,Scalar rhs) {
        Interval r;
        if(static_profile&&active) {
            if(op==CheckedI32Op::Add)r=checked(a.r.lo+rhs.r.lo,a.r.hi+rhs.r.hi);
            else if(op==CheckedI32Op::Subtract)r=checked(a.r.lo-rhs.r.hi,a.r.hi-rhs.r.lo);
            else {
                const std::array<std::int64_t,4> p={a.r.lo*rhs.r.lo,a.r.lo*rhs.r.hi,a.r.hi*rhs.r.lo,a.r.hi*rhs.r.hi};
                const auto mm=std::minmax_element(p.begin(),p.end());r=checked(*mm.first,*mm.second);
            }
        }
        if(optimize_scale&&static_profile&&active&&op==CheckedI32Op::Multiply) {
            // Restrict to a local read and a signed power-of-two literal. No compound
            // expression is duplicated, discarded, or evaluated out of order.
            const Scalar* leaf=nullptr;
            const Scalar* literal=nullptr;
            if(!a.name.empty()&&rhs.name.empty()) {leaf=&a;literal=&rhs;}
            else if(!rhs.name.empty()&&a.name.empty()) {leaf=&rhs;literal=&a;}
            if(leaf&&literal) {
                if(auto* c=llvm::dyn_cast<llvm::ConstantInt>(literal->ir)) {
                    auto scale=checked_i32_scale(c->getSExtValue());
                    if(scale&&checked_i32_scale_interval(*scale,leaf->r.lo,leaf->r.hi))
                        return {guarded_scale(leaf->ir,*scale),r,{}};
                }
            }
        }
        return {emit_checked_i32(b,module,op,a.ir,rhs.ir),r,{}};
    }
    static bool possible(llvm::CmpInst::Predicate op,Interval a,Interval rhs) {
        using C=llvm::CmpInst;
        switch(op) {
            case C::ICMP_SLT:return a.lo<rhs.hi;
            case C::ICMP_SLE:return a.lo<=rhs.hi;
            case C::ICMP_SGT:return a.hi>rhs.lo;
            case C::ICMP_SGE:return a.hi>=rhs.lo;
            case C::ICMP_EQ:return a.lo<=rhs.hi&&rhs.lo<=a.hi;
            case C::ICMP_NE:return !(a.lo==a.hi&&rhs.lo==rhs.hi&&a.lo==rhs.lo);
            default:throw std::runtime_error("invalid i32 predicate");
        }
    }
    static Path restrict(Path p,const std::string& name,llvm::CmpInst::Predicate op,std::int64_t k) {
        using C=llvm::CmpInst;
        auto& r=p->at(name);
        switch(op) {
            case C::ICMP_SLT:r.hi=std::min(r.hi,k-1);break;
            case C::ICMP_SLE:r.hi=std::min(r.hi,k);break;
            case C::ICMP_SGT:r.lo=std::max(r.lo,k+1);break;
            case C::ICMP_SGE:r.lo=std::max(r.lo,k);break;
            case C::ICMP_EQ:r.lo=std::max(r.lo,k);r.hi=std::min(r.hi,k);break;
            case C::ICMP_NE:if(r.lo==k)++r.lo;else if(r.hi==k)--r.hi;break;
            default:throw std::runtime_error("invalid i32 predicate");
        }
        return r.lo>r.hi?Path{}:p;
    }
    Path refine(llvm::CmpInst::Predicate op,const Scalar& a,const Scalar& rhs) const {
        if(!static_profile||!active)return active;
        if(!possible(op,a.r,rhs.r))return {};
        if(!a.name.empty()&&rhs.r.lo==rhs.r.hi)return restrict(active,a.name,op,rhs.r.lo);
        if(!rhs.name.empty()&&a.r.lo==a.r.hi)return restrict(active,rhs.name,llvm::CmpInst::getSwappedPredicate(op),a.r.lo);
        return active;
    }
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
    Scalar constant(std::int64_t v) {return {llvm::ConstantInt::getSigned(i32(),v),{v,v},{}};}
    std::int64_t magnitude() {
        const auto t=peek();if(t.empty()||!digit(t.front()))reject("expected integer literal");
        std::int64_t v=0;
        for(char c:t) {
            if(!digit(c)||v>(2147483648LL-(c-'0'))/10)reject("integer literal out of range");
            v=v*10+c-'0';
        }
        ++at;return v;
    }
    Scalar primary(unsigned depth) {
        if(depth>32)reject("expression depth");
        if(take("-")) {
            if(!peek().empty()&&digit(peek().front())) return constant(-magnitude());
            auto operand=primary(depth+1);return arithmetic(CheckedI32Op::Subtract,constant(0),operand);
        }
        if(take("(")) {auto v=expr(depth+1);need(")");return v;}
        if(!peek().empty()&&digit(peek().front())) {
            const auto v=magnitude();if(v>max)reject("integer literal out of range");return constant(v);
        }
        auto n=name();const auto found=locals.find(n);
        if(found==locals.end())reject("unbound name");
        return {found->second,static_profile&&active?active->at(n):Interval{},n};
    }
    Scalar product(unsigned depth) {
        auto a=primary(depth);
        while(take("*")) {auto rhs=primary(depth);a=arithmetic(CheckedI32Op::Multiply,a,rhs);}
        return a;
    }
    Scalar expr(unsigned depth=0) {
        auto a=product(depth);
        while(peek()=="+"||peek()=="-") {
            const bool add=take("+");if(!add)need("-");
            auto rhs=product(depth);
            a=arithmetic(add?CheckedI32Op::Add:CheckedI32Op::Subtract,a,rhs);
        }
        return a;
    }
    Predicate comparison() {
        auto a=expr();const auto op=peek();
        llvm::CmpInst::Predicate pred;
        if(op=="<")pred=llvm::CmpInst::ICMP_SLT;
        else if(op=="<=")pred=llvm::CmpInst::ICMP_SLE;
        else if(op==">")pred=llvm::CmpInst::ICMP_SGT;
        else if(op==">=")pred=llvm::CmpInst::ICMP_SGE;
        else if(op=="eq")pred=llvm::CmpInst::ICMP_EQ;
        else if(op=="neq")pred=llvm::CmpInst::ICMP_NE;
        else reject("expected signed comparison");
        ++at;auto rhs=expr();return {b.CreateICmp(pred,a.ir,rhs.ir),refine(pred,a,rhs),refine(llvm::CmpInst::getInversePredicate(pred),a,rhs)};
    }
    // Evaluate RHS only through the selected edge. Use the actual post-
    // arithmetic insertion block for phi inputs, not the original RHS block.
    template<class Next>
    Predicate lazy(Predicate left,bool conjunction,Next next) {
        auto* origin=b.GetInsertBlock();
        auto* rhs=llvm::BasicBlock::Create(context,"logic.rhs",fn);
        auto* done=llvm::BasicBlock::Create(context,"logic.done",fn);
        if(conjunction)b.CreateCondBr(left.ir,rhs,done);else b.CreateCondBr(left.ir,done,rhs);
        active=conjunction?left.yes:left.no;
        b.SetInsertPoint(rhs);auto value=next();
        auto* end=b.GetInsertBlock();b.CreateBr(done);b.SetInsertPoint(done);
        auto* phi=b.CreatePHI(llvm::Type::getInt1Ty(context),2,"logic.value");
        phi->addIncoming(llvm::ConstantInt::getBool(context,!conjunction),origin);
        phi->addIncoming(value.ir,end);
        return conjunction?Predicate{phi,value.yes,join(left.no,value.no)}:Predicate{phi,join(left.yes,value.yes),value.no};
    }
    Predicate conjunction() {
        auto a=comparison();
        while(take("&&"))a=lazy(a,true,[&]{return comparison();});
        return a;
    }
    Predicate condition() {
        auto a=conjunction();
        while(take("||"))a=lazy(a,false,[&]{return conjunction();});
        return a;
    }
    void terminal() {need("return");auto v=expr();need(";");b.CreateRet(v.ir);}
public:
    explicit Compiler(std::string_view s,bool require_static=false,bool strength_reduce=false)
        :static_profile(require_static),optimize_scale(strength_reduce) {
        if(strength_reduce&&!require_static)reject("strength reduction requires static admission");
        lex(s);
    }
    std::string compile() {
        need("pub");need("fnc");need("main");need("(");need("i32");auto param=name();
        need(")");need(":");need("i32");need("{");
        fn=llvm::Function::Create(llvm::FunctionType::get(i32(),{i32()},false),llvm::Function::ExternalLinkage,"main",module);
        b.SetInsertPoint(llvm::BasicBlock::Create(context,"entry",fn));
        locals.emplace(param,fn->getArg(0));active->emplace(param,Interval{});
        while(take("const")) {
            need("i32");auto n=name();if(locals.count(n))reject("duplicate binding");
            need("=");auto v=expr();need(";");locals.emplace(n,v.ir);active->emplace(n,v.r);
        }
        if(take("do")) {
            need("if");auto c=condition();need("then");
            auto* yes=llvm::BasicBlock::Create(context,"if.yes",fn);
            auto* no=llvm::BasicBlock::Create(context,"if.no",fn);
            b.CreateCondBr(c.ir,yes,no);active=c.yes;b.SetInsertPoint(yes);terminal();
            active=c.no;b.SetInsertPoint(no);
            if(take("else")) {terminal();need("fi");}
            else {need("fi");terminal();}
        } else terminal();
        need("}");if(at!=tokens.size())reject("trailing source");
        if(llvm::verifyModule(module,nullptr))reject("LLVM verification failed");
        std::string out;llvm::raw_string_ostream stream(out);module.print(stream,nullptr);stream.flush();return out;
    }
};
inline std::string compile(std::string_view s,bool require_static=false,bool strength_reduce=false) {
    return Compiler(s,require_static,strength_reduce).compile();
}
} // namespace oreslang::checked_i32_source
