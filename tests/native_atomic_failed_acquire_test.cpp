// Host-only: failed arithmetic/CAS observations must synchronize with a release.
#include "oreslang/runtime/NativeAtomicScalarV1.hpp"
#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <thread>
using namespace oreslang::runtime::native_ownership_v1;
using I=std::int64_t;
using U=std::uint64_t;
using C=AtomicScalar<I>;
using O=Ordering;
static void require(bool b,const char* why){if(!b){std::cerr<<why<<'\n';std::abort();}}
static I read(C& c,O o){I v=0;require(c.load(&v,o)==AtomicStatus::Ok,"load");return v;}
static void write(C& c,I v){require(c.store(v,O::Release)==AtomicStatus::Ok,"store");}
static void await(C& c,I target,O order){
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    for(;;){I v=read(c,order);require(v<=target,"sequence overshoot");if(v==target)return;
        require(std::chrono::steady_clock::now()<deadline,"timeout");std::this_thread::yield();}
}
static void run(unsigned kind,const char* label){
    constexpr I rounds=10000;constexpr U mask=0x9e3779b97f4a7c15ULL;
    C ready(0),ack(0);std::array<U,2> data{};
    std::thread producer([&]{for(I i=1;i<=rounds;++i){await(ack,i-1,O::Acquire);U v=static_cast<U>(i)*mask;data[0]=v;data[1]=~v;write(ready,i);}});
    std::thread consumer([&]{for(I i=1;i<=rounds;++i){
        // Relaxed observation supplies version selection, not payload synchronization.
        // Coherence and the reverse acknowledgement prevent observing another version.
        await(ready,i,O::Relaxed);
        I previous=-1;
        if(kind==0){require(ready.fetch_add(std::numeric_limits<I>::max(),&previous,O::Acquire)==AtomicStatus::Overflow,"add status");require(previous==-1,"add receipt changed");}
        else if(kind==1){require(ready.fetch_sub(std::numeric_limits<I>::min(),&previous,O::AcqRel)==AtomicStatus::Overflow,"sub status");require(previous==-1,"sub receipt changed");}
        else{require(ready.compare_exchange(&previous,0,O::AcqRel,O::Acquire)==AtomicStatus::Mismatch,"CAS status");require(previous==i,"CAS receipt");}
        U v=static_cast<U>(i)*mask;require(data[0]==v&&data[1]==~v,"stale payload");
        require(read(ready,O::Relaxed)==i,"failed operation published");write(ack,i);
    }});
    producer.join();consumer.join();require(read(ready,O::SeqCst)==rounds&&read(ack,O::SeqCst)==rounds,"final handshake");
    std::cout<<"PASS mode="<<label<<" rounds="<<rounds<<'\n';
}
int main(){run(0,"add_overflow_acquire");run(1,"sub_overflow_acq_rel");run(2,"cas_mismatch_acquire");}
