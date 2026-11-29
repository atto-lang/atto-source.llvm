#include "oreslang/frontend/SsaScalarBlockV1.hpp"
#include <iostream>
#include <limits>
using namespace oreslang::ssa_v1;
int main() {
    std::size_t quotes=0,budgets=0;
    for (unsigned n=0;n<256;++n) {
        bool got=false;
        try { (void)quote(std::string(1,static_cast<char>(n))); got=true; } catch(const std::runtime_error&) {}
        if(got!=(n>=32&&n<127&&n!=34&&n!=92)) return 1;
        ++quotes;
    }
    for (std::size_t d: {0u,4095u,4096u}) for (std::size_t u:{0u,16383u,16384u})
        for (std::size_t x:{0u,1u,2u,4096u,4097u}) for (std::size_t y:{0u,1u,2u,16384u,16385u}) {
            Budget b; b.add(d,u); bool got=false;
            try{b.add(x,y);got=true;}catch(const std::runtime_error&){}
            bool expected=d+x<=4096&&u+y<=16384;
            if(got!=expected || b.defs!=d+(expected?x:0) || b.uses!=u+(expected?y:0))return 2;
            ++budgets;
        }
    for (int a=-4;a<=4;++a)for(int b=-4;b<=4;++b)for(const auto* op:{"add","sub","mul","eq","lt"}) {
        Budget budget; Block block(budget); auto x=block.integer(a),y=block.integer(b);
        const auto t=std::string(op)=="eq"||std::string(op)=="lt"?Type::Bool:Type::Int;
        auto v=block.operands(t,op,{x,y});
        std::cout<<block.finish("main/0",t,v)<<'\n';
        if(budget.defs!=3||budget.uses!=3)return 3;
    }
    { Budget b; Block x(b); auto p=x.param(Type::Int);auto v=x.operands(Type::Int,"call",{p},"inc/1");auto w=x.operands(Type::Int,"call",{v},"inc/1");std::cout<<x.finish("main/1",Type::Int,w)<<'\n'; }
    { Budget b; Block x(b);auto a=x.integer(std::numeric_limits<std::int64_t>::min()),z=x.integer(std::numeric_limits<std::int64_t>::max());auto v=x.operands(Type::Bool,"lt",{a,z});std::cout<<x.finish("main/0",Type::Bool,v)<<'\n'; }
    { Budget b; Block x(b);auto a=x.boolean(false);auto v=x.operands(Type::Bool,"not",{a});std::cout<<x.finish("main/0",Type::Bool,v)<<'\n'; }
    std::cerr<<quotes<<" quote checks, "<<budgets<<" budget checks\n";
}
