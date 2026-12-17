#include "oreslang/runtime/ParallelPartition.hpp"
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
using atto::parallel_partition::split;
static void require(bool ok) { if (!ok) throw std::runtime_error("partition mismatch"); }
int main() {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    constexpr auto maxw = std::numeric_limits<std::uint32_t>::max();
    std::size_t checks=0;
    for (auto n:std::array<std::uint64_t,12>{0,1,2,3,7,8,9,63,64,max/2,max-1,max}) {
        for (std::uint32_t p=1;p<=256;++p) {
            std::uint64_t previous=0;
            for (std::uint32_t w=0;w<p;++w) {
                const auto r=split(n,p,w);
                require(r && r->begin==previous && r->begin<=r->end && r->end<=n);
                // Independent exact oracle: multiply in two 32-bit limbs.
                const auto ref=[&](std::uint64_t i) {
                    const std::uint64_t high=(n>>32)*i, low=(n&0xffffffffu)*i;
                    const std::uint64_t top=high+(low>>32), tail=low&0xffffffffu;
                    return ((top/p)<<32)+(((top%p)<<32)+tail)/p;
                };
                require(r->begin==ref(w)&&r->end==ref(std::uint64_t(w)+1));
                previous=r->end;++checks;
            }
            require(previous==n&&!split(n,p,p));
        }
        for(auto p:{maxw-1,maxw})for(auto w:{0u,1u,p/2,p-2,p-1}) {
            const auto r=split(n,p,w);
            require(r&&r->begin<=r->end&&r->end<=n);
            if(w==0)require(r->begin==0);
            if(w==p-1)require(r->end==n);
            if(w+1<p)require(r->end==split(n,p,w+1)->begin);
            ++checks;
        }
        require(!split(n,0,0));
    }
    require(checks==394872);
    std::cout<<"PARTITION_PASS checks="<<checks<<'\n';
}
