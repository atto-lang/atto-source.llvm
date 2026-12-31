#include "CbcHierarchicalAllocationV1.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <thread>
using L=atto_cbc_v1::HierarchicalLedger<2,2,4>;
static void need(bool ok){if(!ok)std::abort();}
struct Backing {
    unsigned calls=0, freed=0, fail=0;
    L* ledger=nullptr;
    L::Counts expected{};
    std::latch* entered=nullptr; std::latch* resume=nullptr;
    void* allocate(std::size_t n) noexcept {if(++calls==fail)return nullptr;return std::malloc(n);}
    void release(void* p) noexcept {
        if(ledger)need(ledger->used().root==expected);
        if(entered&&freed==0){entered->count_down();resume->wait();}
        std::free(p);++freed;
    }
};
using A=atto_cbc_v1::HierarchicalAllocation<2,2,4,Backing>;
int main(){
    unsigned cases=0,releases=0,rollbacks=0;
    for(unsigned rep=0;rep<32;++rep){
        L l({16,16},{{{12,12},{12,12}}});
        Backing b; b.ledger=&l;b.expected={8,8};
        A a(l,b,0,{8,8});need(a.valid());
        auto peer=l.reserve(1,{5,5});need(peer.has_value());
        std::memset(a.data(0),0x5a,8);std::memset(a.data(1),0xa5,8);
        auto p0=a.data(0),p1=a.data(1);auto before=l.used();
        need(!a.transfer(1)&&l.used()==before&&a.data(0)==p0&&a.data(1)==p1);
        need(l.retire(*peer));need(a.transfer(1));
        need(l.used().root==L::Counts{8,8}&&l.used().child[0]==L::Counts{}&&l.used().child[1]==L::Counts{8,8});
        A moved(std::move(a));need(!a.valid()&&!a.data(0)&&!a.data(1)&&!a.transfer(0));a.reset();
        need(moved.data(0)==p0&&moved.data(1)==p1&&b.calls==2&&b.freed==0);
        for(unsigned i=0;i<8;++i){need(static_cast<unsigned char*>(moved.data(0))[i]==0x5a);need(static_cast<unsigned char*>(moved.data(1))[i]==0xa5);}
        std::latch entered(1),resume(1);b.entered=&entered;b.resume=&resume;
        std::thread worker([&]{moved.reset();});entered.wait();
        need(l.used().root==L::Counts{8,8}&&l.used().child[1]==L::Counts{8,8});
        need(!l.reserve(1,{5,0})&&!l.reserve(1,{0,5}));
        resume.count_down();worker.join();need(!moved.valid()&&b.freed==2&&l.used()==L::Snapshot{});
        moved.reset();need(b.freed==2);releases+=b.freed;
        for(unsigned fail=1;fail<=2;++fail){Backing f;f.fail=fail;f.ledger=&l;f.expected={8,8};A rejected(l,f,0,{8,8});need(!rejected.valid()&&!rejected.data(0)&&!rejected.data(1));need(f.freed==fail-1&&l.used()==L::Snapshot{});releases+=f.freed;++rollbacks;}
        ++cases;
    }
    std::printf("CBC_HIERARCHY_BACKING_PASS cases=%u releases=%u rollbacks=%u\n",cases,releases,rollbacks);
}
