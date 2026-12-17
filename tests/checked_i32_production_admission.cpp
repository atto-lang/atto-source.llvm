// Exercise the real production static admission and LLVM verifier via the
// public source entry point, not a copied interval implementation.
#include "oreslang/backend/CheckedI32Source.hpp"
#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

using I = std::int64_t;
static constexpr I minimum=-2147483648LL, maximum=2147483647LL;
static constexpr std::array<I,15> points{
    minimum,minimum+1,-65536,-46341,-46340,-2,-1,0,1,2,46340,46341,65536,maximum-1,maximum};
static constexpr std::array<I,7> constants{minimum,-46341,-1,0,1,46341,maximum};
static std::uint64_t admitted=0,denied=0,runtime=0;
static I evaluate(I x,I k,char op) {
    switch(op) {case '+':return x+k;case '-':return x-k;case '*':return x*k;}
    throw std::logic_error("invalid oracle operator");
}
static bool fits(I x) {return minimum<=x && x<=maximum;}
static void check(const std::string& source,bool safe) {
    bool accepted=false;
    try {
        const auto ir=oreslang::checked_i32_source::compile(source,true);
        if(ir.find("define i32 @main(i32")==std::string::npos)
            throw std::logic_error("missing native i32 ABI");
        accepted=true;
    } catch(const std::runtime_error& e) {
        if(std::string_view(e.what())!="E_CHECKED_I32_UNPROVEN")
            throw;
    }
    if(accepted!=safe) {
        std::cerr<<"admission mismatch expected="<<safe<<" source="<<source<<'\n';
        throw std::logic_error("production static admission mismatch");
    }
    if(accepted)++admitted;else ++denied;
    const auto ir=oreslang::checked_i32_source::compile(source,false);
    if(ir.find("define i32 @main(i32")==std::string::npos)
        throw std::logic_error("missing runtime i32 ABI");
    ++runtime;
}
int main() {
    for(I lo:points)for(I hi:points)if(lo<=hi)
        for(I k:constants)for(char op:{'+','-','*'}) {
            // For each fixed k the concrete function is affine, so its
            // extrema on the closed interval occur at its endpoints.
            const bool safe=fits(evaluate(lo,k,op))&&fits(evaluate(hi,k,op));
            const auto l=std::to_string(lo),h=std::to_string(hi);
            const auto expression="x "+std::string(1,op)+" "+std::to_string(k);
            const std::string prefix="pub fnc main(i32 x): i32 { do if ";
            check(prefix+"x >= "+l+" && x <= "+h+" then return "+expression+"; else return 0; fi }",safe);
            check(prefix+l+" <= x && "+h+" >= x then return "+expression+"; else return 0; fi }",safe);
            check(prefix+"x < "+l+" || x > "+h+" then return 0; else return "+expression+"; fi }",safe);
        }
    if(admitted+denied!=7560||runtime!=7560||admitted==0||denied==0)
        throw std::logic_error("incomplete generated production corpus");
    std::cout<<"LLVM_I32_PRODUCTION_ADMISSION static_admitted="<<admitted
             <<" static_denied="<<denied<<" runtime_admitted="<<runtime<<'\n';
}
