#include "oreslang/runtime/OwnedSlabByteRange.hpp"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
using oreslang::runtime::detail::owned_slab_range_end;
using S = std::size_t;
constexpr S M = std::numeric_limits<S>::max();
static std::uint64_t cases=0, admitted=0;
static void check(S e,S o,S n) {
    S end=0xabc;
    const auto wide=static_cast<__uint128_t>(o)+n;
    const bool want=wide<=e;
    const bool got=owned_slab_range_end(e,o,n,end);
    if(got!=want || end!=(want?static_cast<S>(wide):S{0xabc})) std::abort();
    ++cases; admitted+=got;
}
static std::uint64_t rng=0x2a839247bd59ac81ULL;
static S next(){rng^=rng<<13;rng^=rng>>7;rng^=rng<<17;return static_cast<S>(rng);}
int main(){
    constexpr std::array<S,16> edges={0,1,2,7,8,15,16,17,1023,1024,M/2,M/2+1,M-3,M-2,M-1,M};
    for(S e:edges)for(S o:edges)for(S n:edges)check(e,o,n);
    for(S e=0;e<64;++e)for(S o=0;o<66;++o)for(S n=0;n<66;++n)check(e,o,n);
    for(unsigned i=0;i<1000000;++i){S e=next(),o=next(),n=next();check(e,o,n);if(o<=e){check(e,o,e-o);if(e-o<M)check(e,o,e-o+1);}}
    std::printf("OWNED_RANGE_PASS cases=%llu admitted=%llu\n",static_cast<unsigned long long>(cases),static_cast<unsigned long long>(admitted));
}
