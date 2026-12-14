// Actual host primitive, bounded message-passing litmus, not a memory model proof.
#include "oreslang/runtime/NativeAtomicScalarV1.hpp"
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <thread>
using namespace oreslang::runtime::native_ownership_v1;
using I=std::int64_t;
using C=AtomicScalar<I>;
using O=Ordering;
static void require(bool b,const char* msg){if(!b){std::cerr<<msg<<'\n';std::abort();}}
static I read(C& c,O o){I v=-1;require(c.load(&v,o)==AtomicStatus::Ok,"load");return v;}
static void write(C& c,I v,O o){require(c.store(v,o)==AtomicStatus::Ok,"store");}
static void run(O publish,O observe,const char* label){
    constexpr I rounds=4096;
    C data(0),ready(0),ack(0);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(15);
    auto await=[&](C& c,I target){for(;;){I x=read(c,observe);require(x<=target,"sequence overshoot");if(x==target)return;require(std::chrono::steady_clock::now()<deadline,"deadline");std::this_thread::yield();}};
    std::thread producer([&]{for(I i=1;i<=rounds;++i){await(ack,i-1);write(data,-17*i,O::Relaxed);write(ready,i,publish);}});
    std::thread consumer([&]{for(I i=1;i<=rounds;++i){await(ready,i);require(read(data,O::Relaxed)==-17*i,"stale payload");write(ack,i,publish);}});
    producer.join();consumer.join();require(read(ack,O::SeqCst)==rounds,"final ack");
    std::cout<<"LLVM_PUBLICATION_PASS mode="<<label<<" rounds="<<rounds<<'\n';
}
int main(){run(O::Release,O::Acquire,"release_acquire");run(O::SeqCst,O::SeqCst,"seq_cst");}
