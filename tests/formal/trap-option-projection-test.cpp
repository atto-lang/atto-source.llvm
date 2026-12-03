#include "oreslang/types/NativeTrapOptionProjection.hpp"
#include <memory>
#include <string>
#include <vector>
#include <iostream>
#include <cstdlib>
#include <cstdint>
#ifdef ATTO_PRODUCTION_AST
#include "oreslang/frontend/Parser.hpp"
using Scalar = oreslang::ScalarType;
using Sum = oreslang::NativeSumType;
using Expr = oreslang::Expression;
#else
// Minimal AST-shaped stand-in: the same template is instantiated on actual
// Expression and NativeSumType in the resolver, but this is not a full build.
enum class Scalar { I64, Bool, String };
struct Sum {
    enum class Kind { Option, Result };
    Kind kind = Kind::Option;
    std::string name = "Option<int>";
    Scalar value_type = Scalar::I64, error_type = Scalar::I64;
    bool trap_error = false;
};
struct Expr {
    enum class Kind { ArrayCall, SumAccess, SumConstruct, Variable, Call };
    Kind kind = Kind::Variable;
    std::string name, resolved_class, sum_type;
    std::unique_ptr<Expr> left, right, condition, condition_lhs, condition_rhs, when_true, when_false;
    std::vector<std::unique_ptr<Expr>> arguments;
    std::vector<std::string> type_arguments, argument_names;
    bool type_arguments_present=false, native_box_read=false, pipeline_stage=false, trap_origin=false;
};
#endif
static Sum descriptor() {
    Sum s{}; s.kind=Sum::Kind::Option; s.name="Option<int>";
    s.value_type=Scalar::I64; s.error_type=Scalar::I64; s.trap_error=false;
    return s;
}
static unsigned cases=0;
static void require(bool b) { if(!b) { std::cerr<<"failure case "<<cases<<'\n'; std::abort(); } ++cases; }
static Expr make(bool is_ok, bool already_access) {
    Expr query{};
    query.kind=already_access?Expr::Kind::SumAccess:Expr::Kind::ArrayCall;
    query.name=is_ok?"is_ok":"is_err";
    query.left=std::make_unique<Expr>();
    query.left->kind=Expr::Kind::SumConstruct; query.left->name="Ok"; query.left->trap_origin=true;
    query.left->arguments.push_back(std::make_unique<Expr>());
    query.left->arguments.front()->kind=Expr::Kind::Variable;
    query.left->arguments.front()->name="original";
    return query;
}
// Structural flags independently varied, with mutations on all three nodes.
static void mutate(Expr& e, unsigned bit) {
    switch(bit) {
        case 0: e.right=std::make_unique<Expr>(); break;
        case 1: e.condition=std::make_unique<Expr>(); break;
        case 2: e.condition_lhs=std::make_unique<Expr>(); break;
        case 3: e.condition_rhs=std::make_unique<Expr>(); break;
        case 4: e.when_true=std::make_unique<Expr>(); break;
        case 5: e.when_false=std::make_unique<Expr>(); break;
        case 6: e.type_arguments_present=true; break;
        case 7: e.type_arguments.emplace_back(); break;
        case 8: e.argument_names.push_back("named"); break;
        case 9: e.native_box_read=true; break;
        case 10: e.pipeline_stage=true; break;
        case 11: e.resolved_class="Hidden"; break;
        case 12: e.sum_type="Result<int,Error>"; break;
        default: std::abort();
    }
}
int main() {
    for(bool ok:{false,true}) for(bool access:{false,true}) {
        for(unsigned mask=0;mask<8192;++mask) for(unsigned level=0;level<3;++level) {
            auto q=make(ok,access); auto* old=q.left.get(); auto* child=old->arguments.front().get();
            Expr* target=level==0?&q:level==1?old:child;
            for(unsigned bit=0;bit<13;++bit) if(mask&(1u<<bit)) mutate(*target,bit);
            bool fused=oreslang::fuse_native_option_trap_query(q,descriptor());
            require(fused==(mask==0));
            require(fused?(q.left.get()==child&&q.name==(ok?"is_some":"is_none")):(q.left.get()==old&&q.name==(ok?"is_ok":"is_err")));
        }
        for(unsigned bad=0;bad<6;++bad) {
            auto q=make(ok,access); Sum s=descriptor();
            switch(bad){case 0:s.kind=Sum::Kind::Result;break;case 1:s.name="Option<bool>";break;case 2:s.value_type=Scalar::Bool;break;case 3:s.error_type=Scalar::String;break;case 4:s.trap_error=true;break;case 5:s.name="Result<int,Error>";break;}
            require(!oreslang::fuse_native_option_trap_query(q,s));
        }
        for(unsigned bad=0;bad<12;++bad) {
            auto q=make(ok,access); auto& trap=*q.left; auto& leaf=*trap.arguments.front();
            switch(bad){case 0:q.name="unwrap";break;case 1:q.kind=Expr::Kind::Call;break;case 2:q.trap_origin=true;break;case 3:q.arguments.push_back(std::make_unique<Expr>());break;case 4:trap.trap_origin=false;break;case 5:trap.name="Err";break;case 6:trap.left=std::make_unique<Expr>();break;case 7:leaf.kind=Expr::Kind::Call;break;case 8:leaf.name.clear();break;case 9:leaf.trap_origin=true;break;case 10:leaf.left=std::make_unique<Expr>();break;case 11:leaf.arguments.push_back(std::make_unique<Expr>());break;}
            require(!oreslang::fuse_native_option_trap_query(q,descriptor()));
        }
        {auto q=make(ok,access);q.left.reset();require(!oreslang::fuse_native_option_trap_query(q,descriptor()));}
        {auto q=make(ok,access);q.left->arguments.clear();require(!oreslang::fuse_native_option_trap_query(q,descriptor()));}
        {auto q=make(ok,access);q.left->arguments.front().reset();require(!oreslang::fuse_native_option_trap_query(q,descriptor()));}
    }
    std::cout<<"projection host assertions="<<cases<<" failures=0\n";
}
