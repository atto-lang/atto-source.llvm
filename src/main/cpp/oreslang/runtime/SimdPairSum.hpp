#pragma once
// The fixed operation tree requires IEEE special values and strict association.
#if defined(__FAST_MATH__) || (defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__ > 0)
#error "Atto fixed-tree reduction requires strict floating-point compilation"
#endif
#include <cstddef>
#include <stdexcept>
#if !defined(ATTO_PAIR_SUM_SCALAR_ONLY) && (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define ATTO_PAIR_SUM_X86 1
#endif
namespace atto::compute {
enum class PairIsa { automatic, scalar, avx2, avx512 };
using PairKernel=void(*)(const double*,double*,std::size_t);
// Input has 2*pairs elements, output has pairs; spans must not overlap.
// Zero pairs permits null pointers. ATTO_PAIR_SUM_SCALAR_ONLY must be
// consistent across every translation unit in a program.
inline void pair_scalar(const double* in,double* out,std::size_t pairs){
    for(std::size_t i=0;i<pairs;++i)out[i]=in[2*i]+in[2*i+1];
}
#if defined(ATTO_PAIR_SUM_X86)
__attribute__((target("avx2"))) inline void pair_avx2(const double* in,double* out,std::size_t pairs){
    if(pairs==0)return;
    std::size_t i=0;
    for(;pairs-i>=4;i+=4){
        const auto a=_mm256_loadu_pd(in+2*i), b=_mm256_loadu_pd(in+2*i+4);
        const auto sums=_mm256_hadd_pd(a,b);
        _mm256_storeu_pd(out+i,_mm256_permute4x64_pd(sums,0xd8));
    }
    pair_scalar(in+2*i,out+i,pairs-i);
}
__attribute__((target("avx512f"))) inline void pair_avx512(const double* in,double* out,std::size_t pairs){
    if(pairs==0)return;
    std::size_t i=0;
    const auto even=_mm512_setr_epi64(0,2,4,6,8,10,12,14);
    const auto odd=_mm512_setr_epi64(1,3,5,7,9,11,13,15);
    for(;pairs-i>=8;i+=8){
        const auto a=_mm512_loadu_pd(in+2*i), b=_mm512_loadu_pd(in+2*i+8);
        const auto x=_mm512_permutex2var_pd(a,even,b), y=_mm512_permutex2var_pd(a,odd,b);
        _mm512_storeu_pd(out+i,_mm512_add_pd(x,y));
    }
    pair_scalar(in+2*i,out+i,pairs-i);
}
#endif
inline bool pair_isa_available(PairIsa isa){
    if(isa==PairIsa::scalar||isa==PairIsa::automatic)return true;
#if defined(ATTO_PAIR_SUM_X86)
    if(isa==PairIsa::avx2)return __builtin_cpu_supports("avx2");
    if(isa==PairIsa::avx512)return __builtin_cpu_supports("avx512f");
#endif
    return false;
}
inline PairKernel select_pair_kernel(PairIsa isa){
    if(isa==PairIsa::automatic){
        if(pair_isa_available(PairIsa::avx512))isa=PairIsa::avx512;
        else if(pair_isa_available(PairIsa::avx2))isa=PairIsa::avx2;
        else isa=PairIsa::scalar;
    }
    if(!pair_isa_available(isa))throw std::invalid_argument("unavailable pair-sum ISA");
#if defined(ATTO_PAIR_SUM_X86)
    if(isa==PairIsa::avx512)return pair_avx512;
    if(isa==PairIsa::avx2)return pair_avx2;
#endif
    return pair_scalar;
}
} // namespace atto::compute
#undef ATTO_PAIR_SUM_X86
