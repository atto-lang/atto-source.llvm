// Actual host allocation ordering, not compiled guest or general Array ABI.
#include "MultiPoolScopedAllocationV1.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
using namespace atto_multi_pool_v1;
using L=Ledger<2,2>;
static void need(bool b){if(!b)std::abort();}
struct Backing {
    L& ledger;
    bool fail=false;
    unsigned attempts=0,frees=0;
    void* live=nullptr;
    void* allocate(std::size_t n) noexcept {
        need(n==248 && !live && ledger.used()==L::Counts{248,8});
        ++attempts;
        if(fail)return nullptr;
        live=std::calloc(n,1);
        need(live!=nullptr);
        return live;
    }
    void release(void* p) noexcept {
        need(p==live && ledger.used()==L::Counts{248,8});
        std::free(p);live=nullptr;++frees;
    }
};
int main(){
    unsigned faults=0,retries=0;
    for(unsigned offset=0;offset<241;++offset){
        L ledger({248,8});MallocBacking peer_backing;
        {
            ScopedAllocation<2,2> peer(ledger,peer_backing,{std::nullopt,8});
            need(peer.valid());auto* sibling=static_cast<unsigned char*>(peer.data(1));
            std::memset(sibling,91,8);
            for(unsigned fault=1;fault<=2;++fault){
                Backing b{ledger,fault==1};
                {
                    ScopedAllocation<2,2,Backing> scope(ledger,b,{248,std::nullopt});
                    need(scope.valid()==(fault==2));
                    if(scope.valid())static_cast<unsigned char*>(scope.data(0))[offset]=17;
                    // Caller abandons the staged allocation before publication.
                }
                need(!b.live && b.attempts==1 && b.frees==fault-1);
                need(ledger.used()==L::Counts{0,8});
                need(std::all_of(sibling,sibling+8,[](auto x){return x==91;}));
                ++faults;b.fail=false;
                {
                    ScopedAllocation<2,2,Backing> retry(ledger,b,{248,std::nullopt});
                    need(retry.valid());auto* data=static_cast<unsigned char*>(retry.data(0));
                    need(std::all_of(data,data+248,[](auto x){return x==0;}));
                    data[offset]=42;need(data[offset]==42);
                }
                need(!b.live && b.attempts==2 && b.frees==fault);
                need(ledger.used()==L::Counts{0,8});
                need(std::all_of(sibling,sibling+8,[](auto x){return x==91;}));
                ++retries;
            }
        }
        need(ledger.used()==L::Counts{0,0});
    }
    need(faults==482 && retries==482);
    std::printf("SCOPED_ARRAY_FAILURE_PASS faults=%u retries=%u\n",faults,retries);
}
