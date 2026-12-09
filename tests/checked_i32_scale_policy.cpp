#include "CheckedI32Scale.hpp"
#include <cstdlib>
#include <iostream>
#include <limits>
#include <array>
using namespace oreslang;
static void require(bool ok) { if(!ok) std::abort(); }
int main() {
    std::uint64_t factors=0,intervals=0,witnesses=0;
    for(std::int64_t f=-65536;f<=65536;++f) {
        bool expected=false;
        for(unsigned k=1;k<=30;++k) if(f==(INT64_C(1)<<k))expected=true;
        require(bool(checked_i32_scale(f))==expected);++factors;
    }
    for(auto f:std::array<std::int64_t,6>{INT64_MIN,INT64_MAX,INT64_C(2147483648),INT64_C(1073741823),INT64_C(1073741824),INT64_C(1073741825)}) {
        require(bool(checked_i32_scale(f))==(f==1073741824));++factors;
    }
    for(unsigned k=1;k<=30;++k) {
        auto f=INT64_C(1)<<k;
        auto s=checked_i32_scale(f);require(s&&s->shift==k);++factors;
        std::array<std::int64_t,11> edges={INT32_MIN,INT32_MAX,s->lo-1,s->lo,s->lo+1,s->hi-1,s->hi,s->hi+1,-1,0,1};
        for(auto a:edges)for(auto b:edges) {
            if(a<INT32_MIN||a>INT32_MAX||b<INT32_MIN||b>INT32_MAX)continue;
            bool safe=a<=b&&a*f>=INT32_MIN&&b*f<=INT32_MAX;
            require(checked_i32_scale_interval(*s,a,b)==safe);++intervals;
        }
        for(std::int64_t x=-32768;x<=32767;++x) {
            auto product=x*f;
            bool safe=product>=INT32_MIN&&product<=INT32_MAX;
            require(checked_i32_scale_interval(*s,x,x)==safe);
            if(safe) {
                auto bits=static_cast<std::uint32_t>(x)<<s->shift;
                auto decoded=bits<=INT32_MAX?std::int64_t(bits):std::int64_t(bits)-INT64_C(4294967296);
                require(decoded==product);
            }
            ++witnesses;
        }
    }
    std::cout<<"LLVM_I32_SCALE_POLICY_PASS factors="<<factors<<" intervals="<<intervals<<" witnesses="<<witnesses<<'\n';
}
