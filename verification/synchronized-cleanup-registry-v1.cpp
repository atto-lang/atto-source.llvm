#include "CbcSynchronizedCleanupRegistryV1.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <thread>
using namespace atto_cbc_v1;
static void need(bool b){if(!b)std::abort();}
struct Obj;
using Reg=SynchronizedCleanupRegistry<Obj,1,1,std::uint8_t>;
struct Obj {Reg& reg;unsigned& calls;~Obj() noexcept {++calls;need(reg.tick(1)==Reg::Tick::busy);}};
static Reg::Owners make(Reg& r,unsigned& calls){Reg::Owners a{};a[0].reset(new Obj{r,calls});return a;}
int main(){
    // Every serialization of two distinct cancellation callers and a terminal tick.
    std::array<unsigned,3> p{0,1,2};unsigned serial=0;
    do {Reg r;unsigned calls=0;auto a=make(r,calls);auto h=r.admit({},a);need(h&&!a[0]);
        std::array<int,3> result{};for(auto op:p){if(op<2)result[op]=r.request_cancel(*h);else result[2]=r.tick(1)==Reg::Tick::cancelled;}
        need(calls==1&&!r.contains(*h)&&!r.request_cancel(*h));
        std::printf("%u%u%u\t%d%d%d\n",p[0],p[1],p[2],result[0],result[1],result[2]);++serial;
    }while(std::next_permutation(p.begin(),p.end()));
    unsigned races=0;
    for(unsigned i=0;i<256;++i){
        Reg r;unsigned calls=0;auto a=make(r,calls);auto h=r.admit({},a);need(h&&!a[0]);
        std::barrier start(3);bool aok=false,bok=false;
        std::thread t1([&]{start.arrive_and_wait();aok=r.request_cancel(*h);});
        std::thread t2([&]{start.arrive_and_wait();bok=r.request_cancel(*h);});
        start.arrive_and_wait();auto outcome=r.tick(1);t1.join();t2.join();
        need(!(aok&&bok));need(outcome==(aok||bok?Reg::Tick::cancelled:Reg::Tick::completed));
        need(calls==1&&!r.contains(*h)&&!r.request_cancel(*h));++races;
        // Same slot's replacement must not be affected by the old handle.
        auto b=make(r,calls);auto h2=r.admit({},b);need(h2&&h2->slot()==h->slot()&&h2->generation()!=h->generation());
        need(!r.request_cancel(*h)&&r.tick(1)==Reg::Tick::completed&&calls==2);
    }
    // Recreate at exactly the same address; both slot and generation repeat.
    alignas(Reg) std::byte storage[sizeof(Reg)];unsigned calls=0;
    auto* first=::new(storage) Reg;auto a=make(*first,calls);auto old=first->admit({},a);need(old.has_value());first->~Reg();need(calls==1);
    auto* second=::new(storage) Reg;auto b=make(*second,calls);auto fresh=second->admit({},b);need(fresh&&fresh->slot()==old->slot()&&fresh->generation()==old->generation());
    need(!second->contains(*old)&&!second->request_cancel(*old));need(second->request_cancel(*fresh)&&second->tick(1)==Reg::Tick::cancelled);second->~Reg();need(calls==2);
    // Concurrent registry creation: a handle from another live registry never authenticates.
    for(unsigned i=0;i<64;++i){
        std::barrier start(2);std::optional<Reg::Handle> x,y;
        auto body=[&](auto& own,auto& other){Reg r;unsigned n=0;auto v=make(r,n);own=r.admit({},v);need(own.has_value());start.arrive_and_wait();need(!r.request_cancel(*other));need(r.tick(1)==Reg::Tick::completed&&n==1);};
        std::thread t([&]{body(x,y);});body(y,x);t.join();
    }
    std::fprintf(stderr,"CBC_SYNC_REGISTRY_PASS serial=%u races=%u replacement=256 address_reuse=1 parallel_id_pairs=64\n",serial,races);
}
