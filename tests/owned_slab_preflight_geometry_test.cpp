// HOST_ONLY: real backing header preflight versus independent wide-integer oracle.
#include "oreslang/runtime/ActorSlabHeap.hpp"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
using namespace oreslang::runtime;
static std::uint64_t checks=0;
static std::uint64_t seed=0x9b3c70218ad6f52dULL;
static std::uint64_t rng(){seed^=seed<<13;seed^=seed>>7;seed^=seed<<17;return seed;}
template<std::size_t P> void compare(std::size_t bytes,std::uint32_t cap){
    const __uint128_t reserve=static_cast<__uint128_t>(bytes)-(bytes%P);
    const bool expected=cap>0 && cap<=1073741823u && reserve>=64 && reserve<=__uint128_t(4294967295ULL)*8 && (__uint128_t(cap)*8+64<=reserve);
    const bool actual=BasicActorSlabHeap<P>::scoped_handle_capacity_fits(bytes,cap);
    if(actual!=expected){
        std::fprintf(stderr,"PREFLIGHT_MISMATCH page=%zu bytes=%zu cap=%u expected=%d actual=%d\n",P,bytes,cap,expected,actual);
        std::exit(1);
    }
    ++checks;
}
template<std::size_t P> void profile(){
    const std::size_t bs[]={0,1,63,64,P-1,P,P+1,16383,16384,16385,static_cast<std::size_t>(34359738360ULL),static_cast<std::size_t>(34359738361ULL),SIZE_MAX};
    const std::uint32_t caps[]={0,1,2,120,121,504,505,2039,2040,2041,1073741823,1073741824,UINT32_MAX};
    for(auto b:bs)for(auto c:caps)compare<P>(b,c);
    for(unsigned i=0;i<100000;++i){const auto b=static_cast<std::size_t>(rng());const auto c=static_cast<std::uint32_t>(rng());compare<P>(b,c);compare<P>(b%34359738361ULL,c%1073741824u);}
    // Probe both sides of the exact handle-table and page boundaries. Fixed
    // page counts are small enough to remain representable on 32-bit hosts.
    for(std::size_t pages=1;pages<=1024;++pages){
        const std::size_t bytes=pages*P;
        const auto cap=static_cast<std::uint32_t>((bytes-64)/8);
        for(auto b:{bytes-1,bytes,bytes+1})
            for(auto c:{cap-1,cap,cap+1})compare<P>(b,c);
    }
}
int main(){profile<1024>();profile<2048>();profile<4096>();
    if(checks!=628155){std::fprintf(stderr,"PREFLIGHT_CENSUS_MISMATCH %llu\n",(unsigned long long)checks);return 1;}
    std::printf("PREFLIGHT_GEOMETRY_PASS profiles=3 comparisons=%llu\n",(unsigned long long)checks);
}
