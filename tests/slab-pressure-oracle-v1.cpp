#include "SlabMemoryPressureV1.hpp"
#include <array>
#include <cstdio>
#include <cinttypes>
#include <cassert>
using namespace oreslang::runtime;
int main(){
    constexpr std::array<std::uint64_t,8> v{0,1,2,4096,8192,9007199254740993ULL,9223372036854775807ULL,18446744073709551615ULL};
    unsigned total=0,accepted=0;
    for(bool retired:{false,true})for(auto l:v)for(auto c:v)for(auto b:v)for(auto r:v)for(auto o:v){
        const auto p=checked_slab_memory_pressure_v1(retired,l,c,b,r,o);++total;
        if(p){++accepted;std::printf("%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",p->live_block_bytes,p->committed_bytes,p->budget_bytes,p->reserved_bytes,p->live_objects);}
    }
    assert(total==65536 && accepted==336);
    std::fprintf(stderr,"CPP_PRESSURE_PASS %u %u %u\n",total,accepted,total-accepted);
}
