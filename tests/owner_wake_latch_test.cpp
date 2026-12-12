#include "OwnerWakeLatch.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <thread>
using oreslang::runtime::OwnerWakeLatch;
using W=OwnerWakeLatch::Wait;
using namespace std::chrono_literals;
static void check(bool ok){if(!ok)std::abort();}
int main(){
    OwnerWakeLatch latch;
    check(latch.wait_for(0ms)==W::timeout);
    check(latch.signal()&&latch.signal());
    check(latch.wait_for(0ms)==W::ready);
    check(latch.wait_for(0ms)==W::timeout);
    std::thread foreign([&]{check(latch.wait_for(0ms)==W::foreign);});
    foreign.join();
    constexpr unsigned rounds=20000;
    std::atomic<unsigned> published{0},signaled{0},observed{0};
    std::thread producer([&]{
        for(unsigned i=1;i<=rounds;++i){
            while(observed.load(std::memory_order_acquire)!=i-1)std::this_thread::yield();
            published.store(i,std::memory_order_release);
            check(latch.signal());
            signaled.store(i,std::memory_order_release);
        }
    });
    for(unsigned i=1;i<=rounds;++i){
        // Alternate between notification before wait and unconstrained race.
        if(i%2==0)while(signaled.load(std::memory_order_acquire)!=i)std::this_thread::yield();
        check(latch.wait_for(2000ms)==W::ready);
        check(published.load(std::memory_order_acquire)==i);
        observed.store(i,std::memory_order_release);
    }
    producer.join();
    check(latch.signal());latch.close();
    check(!latch.signal());
    check(latch.wait_for(0ms)==W::ready);
    check(latch.wait_for(0ms)==W::closed);
    OwnerWakeLatch closing;
    std::thread closer([&]{closing.close();});
    check(closing.wait_for(2000ms)==W::closed);
    closer.join();
    std::unique_ptr<OwnerWakeLatch> orphan;
    std::thread original([&]{orphan=std::make_unique<OwnerWakeLatch>();});
    original.join();
    for(unsigned i=0;i<64;++i){
        std::thread replacement([&]{
            OwnerWakeLatch local;
            check(local.signal()&&local.wait_for(0ms)==W::ready);
            check(orphan->wait_for(0ms)==W::foreign);
        });
        replacement.join();
    }
    orphan->close();
    std::cout<<"OWNER_WAKE_PASS "<<rounds<<" handshakes; coalescing, timeout, foreign wait and close checked\n";
}
