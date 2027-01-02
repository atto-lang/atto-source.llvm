// HOST_ONLY: actual shared scoped allocation under nested host C++ unwind.
#include "MultiPoolScopedAllocationV1.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <type_traits>
using L=atto_multi_pool_v1::Ledger<2,3>;
static void need(bool v){if(!v)std::abort();}
struct Backing {
    L& ledger;
    L::Counts charge;
    int fail;
    std::array<void*,2> ptr{};
    std::array<std::size_t,2> size{};
    int attempts=0,allocs=0,frees=0;
    void* allocate(std::size_t n) noexcept {
        need(ledger.used()==charge && attempts<2 && n>0);
        const int i=attempts++;
        if(i==fail)return nullptr;
        ptr[i]=std::malloc(n);need(ptr[i]!=nullptr);size[i]=n;++allocs;
        auto* b=static_cast<unsigned char*>(ptr[i]);b[0]=0xa5;b[n-1]=0xa5;
        return ptr[i];
    }
    void release(void* p) noexcept {
        need(ledger.used()==charge && p!=nullptr);
        const int i=p==ptr[0]?0:1;
        need(p==ptr[i] && size[i]>0);
        auto* b=static_cast<unsigned char*>(p);need(b[0]==0xa5 && b[size[i]-1]==0xa5);
        std::free(p);ptr[i]=nullptr;++frees;
    }
};
using Scope=atto_multi_pool_v1::ScopedAllocation<2,3,Backing>;
static_assert(!std::is_copy_constructible_v<Scope> && !std::is_move_constructible_v<Scope>);
static_assert(std::is_nothrow_destructible_v<Scope>);
struct Marker{};
static void run(unsigned a,unsigned b,unsigned c,unsigned d,int mode){
    const L::Counts peer{1,1},outer{1+a,1+b},full{1+a+c,1+b+d};
    L ledger(full);auto r=ledger.reserve({1,1});need(r.has_value());
    Backing x{ledger,outer,-1},y{ledger,full,mode==3?0:mode==4?1:-1};
    bool caught_outer=false,caught_inner=false;
    try {
        Scope first(ledger,x,{a,b});need(first.valid() && ledger.used()==outer);
        if(mode==5)throw Marker{};
        try {
            Scope second(ledger,y,{c,d});
            if(mode==3||mode==4){need(!second.valid() && ledger.used()==outer);}
            else {
                need(second.valid() && ledger.used()==full);
                need(!ledger.reserve({0,0}).has_value()); // slot limit, even zero charge
                need(second.data(0)==y.ptr[0] && second.data(1)==y.ptr[1]);
                if(mode==1||mode==2)throw Marker{};
            }
        }catch(const Marker&){
            caught_inner=true;need(ledger.used()==outer && y.allocs==y.frees);
            if(mode==2)throw;
        }
        need(ledger.used()==outer && first.data(0)==x.ptr[0] && first.data(1)==x.ptr[1]);
        need(y.allocs==y.frees);
        // Released inner slot and bytes can be reused without disturbing outer.
        auto retry=ledger.reserve({c,d});need(retry.has_value() && ledger.used()==full);
        need(ledger.acknowledge_reclaim(*retry) && ledger.used()==outer);
        need(!ledger.acknowledge_reclaim(*retry));
    }catch(const Marker&){caught_outer=true;need(ledger.used()==peer);}
    need(caught_inner==(mode==1||mode==2));need(caught_outer==(mode==2||mode==5));
    need(x.allocs==2 && x.frees==2 && y.allocs==y.frees);
    need(y.allocs==(mode==5||mode==3?0:mode==4?1:2));
    need(ledger.used()==peer && ledger.acknowledge_reclaim(*r));
    need(ledger.used()==L::Counts{0,0} && !ledger.acknowledge_reclaim(*r));
}
int main(){
    unsigned cases=0;
    for(unsigned a=1;a<=4;++a)for(unsigned b=1;b<=4;++b)
      for(unsigned c=1;c<=4;++c)for(unsigned d=1;d<=4;++d)
        for(int mode=0;mode<6;++mode){run(a,b,c,d,mode);++cases;}
    need(cases==1536);
    std::printf("SCOPED_UNWIND_PASS cases=%u modes=6 final_live=0\n",cases);
}
