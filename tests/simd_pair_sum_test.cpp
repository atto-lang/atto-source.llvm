#include "oreslang/runtime/FixedTreeF64Reduction.hpp"
#include <cmath>
#include <cstring>
#include <iostream>
#include <cstdint>
using namespace atto::compute;
void require(bool ok){if(!ok)throw std::runtime_error("SIMD pair mismatch");}
std::uint64_t bits(double v){std::uint64_t b;std::memcpy(&b,&v,8);return b;}
bool same(double a,double b){return (std::isnan(a)&&std::isnan(b))||bits(a)==bits(b);}
int main(){
    std::size_t cells=0, cases=0, trees=0, available=0;
    const auto max=std::numeric_limits<double>::max(), tiny=std::numeric_limits<double>::denorm_min();
    const std::vector<double> pool{0,-0.0,1,-1,1e16,-1e16,tiny,-tiny,max,-max,0.1,-0.1};
    for(auto isa:{PairIsa::scalar,PairIsa::avx2,PairIsa::avx512,PairIsa::automatic}){
        if(!pair_isa_available(isa)){
            bool denied=false;try{(void)select_pair_kernel(isa);}catch(const std::invalid_argument&){denied=true;}require(denied);
            std::cout<<"ISA unavailable "<<static_cast<int>(isa)<<'\n';continue;
        }
        ++available;const auto kernel=select_pair_kernel(isa);
        kernel(nullptr,nullptr,0);
        for(std::size_t n=0;n<=257;++n){
            std::vector<double> in(2*n+3,-123.5),out(n+3,-99.25);
            for(std::size_t i=0;i<2*n;++i)in[i+1]=pool[(i*i+3*i+n)%pool.size()];
            auto before=in;
            kernel(in.data()+1,out.data()+1,n);
            for(std::size_t i=0;i<n;++i)require(same(out[i+1],in[2*i+1]+in[2*i+2]));
            require(out.front()==-99.25&&out[n+1]==-99.25&&out[n+2]==-99.25);
            require(in==before);++cases;cells+=n;
        }
        for(std::size_t n:{0u,1u,3u,7u,8u,9u,17u,33u,129u,257u}){
            std::vector<double> in(n);for(std::size_t i=0;i<n;++i)in[i]=pool[(i*7+n)%pool.size()];
            const auto expected=fixed_tree_sum(in,1,PairIsa::scalar);
            for(unsigned w:{1u,2u,4u,7u}){require(same(fixed_tree_sum(in,w,isa),expected));++trees;}
        }
        std::cout<<"ISA exercised "<<static_cast<int>(isa)<<'\n';
    }
    bool unknown_denied=false;
    try{(void)select_pair_kernel(static_cast<PairIsa>(999));}catch(const std::invalid_argument&){unknown_denied=true;}
    require(unknown_denied);
#ifdef ATTO_PAIR_SUM_SCALAR_ONLY
    require(available==2&&select_pair_kernel(PairIsa::automatic)==pair_scalar);
#endif
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    const auto saved=_mm_getcsr();
    for(unsigned mode:{1u<<6,1u<<15,(1u<<6)|(1u<<15),1u<<13,2u<<13,3u<<13}){
        _mm_setcsr(saved|mode);
        bool denied=false;
        try{(void)fixed_tree_sum({tiny,tiny},2);}catch(const std::invalid_argument&){denied=true;}
        _mm_setcsr(saved);
        require(denied);
    }
    require(same(fixed_tree_sum({tiny,tiny},2),2*tiny));
#endif
    require(available>=2&&cases==available*258&&cells==available*33153&&trees==available*40);
    std::cout<<"SIMD_PAIR_PASS cases="<<cases<<" cells="<<cells<<" trees="<<trees<<'\n';
}
