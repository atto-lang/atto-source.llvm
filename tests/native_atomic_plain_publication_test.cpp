// Host-only: ordinary two-word payload synchronized by actual native atomic cells.
#include "oreslang/runtime/NativeAtomicScalarV1.hpp"
#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
using namespace oreslang::runtime::native_ownership_v1;
using I=std::int64_t;
using U=std::uint64_t;
using C=AtomicScalar<I>;
using O=Ordering;
static void require(bool b,const char* why){if(!b){std::cerr<<why<<'\n';std::abort();}}
static I read(C& c,O o){I v=0;require(c.load(&v,o)==AtomicStatus::Ok,"load");return v;}
static void write(C& c,I v,O o){require(c.store(v,o)==AtomicStatus::Ok,"store");}
static void await(C& c,I target,O order){
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    for(;;){I v=read(c,order);require(v<=target,"sequence overshoot");if(v==target)return;
        require(std::chrono::steady_clock::now()<deadline,"timeout");std::this_thread::yield();}
}
static void run(O publish,O observe,const char* label){
    constexpr I rounds=10000;constexpr U mask=0x9e3779b97f4a7c15ULL;
    C ready(0),ack(0);std::array<U,2> data{};
    std::thread producer([&]{for(I i=1;i<=rounds;++i){await(ack,i-1,observe);U v=static_cast<U>(i)*mask;data[0]=v;data[1]=~v;write(ready,i,publish);}});
    std::thread consumer([&]{for(I i=1;i<=rounds;++i){await(ready,i,observe);U v=static_cast<U>(i)*mask;require(data[0]==v&&data[1]==~v,"stale payload");write(ack,i,publish);}});
    producer.join();consumer.join();require(read(ready,O::SeqCst)==rounds&&read(ack,O::SeqCst)==rounds,"final handshake");
    std::cout<<"PASS mode="<<label<<" rounds="<<rounds<<'\n';
}
int main(){run(O::Release,O::Acquire,"release_acquire");run(O::SeqCst,O::SeqCst,"seq_cst");}
