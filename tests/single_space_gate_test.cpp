#include "SingleSpaceGate.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
using oreslang::runtime::SingleSpaceGate;
using R=SingleSpaceGate::Result;
static void check(bool ok){if(!ok)std::abort();}
int main(){
    SingleSpaceGate gate;
    std::atomic<unsigned> denied{0},calls{0};
    std::vector<std::thread> foreign;
    for(unsigned t=0;t<4;++t)foreign.emplace_back([&]{
        for(unsigned i=0;i<20000;++i){
            check(gate.try_run([&]{++calls;})==R::foreign);++denied;
        }
    });
    for(unsigned i=0;i<20000;++i){
        check(gate.try_run([&]{
            ++calls;
            check(gate.try_run([&]{++calls;})==R::busy);
        })==R::ran);
    }
    for(auto& t:foreign)t.join();
    check(denied==80000 && calls==20000);
    try{gate.try_run([]{throw std::runtime_error("turn failure");});check(false);}
    catch(const std::runtime_error&){}
    check(gate.try_run([]{})==R::ran);
    std::atomic<bool> entered{false},sealed{false};
    std::thread closer([&]{
        while(!entered.load(std::memory_order_acquire))std::this_thread::yield();
        gate.seal();
        check(!gate.retired());
        sealed.store(true,std::memory_order_release);
    });
    check(gate.try_run([&]{
        entered.store(true,std::memory_order_release);
        while(!sealed.load(std::memory_order_acquire))std::this_thread::yield();
        check(!gate.retired());
        check(gate.try_run([]{})==R::closed);
    })==R::ran);
    closer.join();
    check(gate.retired() && gate.try_run([]{})==R::closed);
    std::unique_ptr<SingleSpaceGate> orphan;
    std::thread original([&]{orphan=std::make_unique<SingleSpaceGate>();});
    original.join();
    for(unsigned i=0;i<64;++i){
        std::thread replacement([&]{
            SingleSpaceGate local;
            check(local.try_run([]{})==R::ran);
            check(orphan->try_run([]{})==R::foreign);
        });
        replacement.join();
    }
    orphan->seal();check(orphan->retired());
    // Distinct memory spaces may run concurrently on distinct owner lanes.
    std::atomic<unsigned> active{0};
    std::atomic<bool> overlapped{false};
    auto independent=[&]{
        SingleSpaceGate local;
        check(local.try_run([&]{
            if(active.fetch_add(1,std::memory_order_acq_rel)==1)
                overlapped.store(true,std::memory_order_release);
            while(!overlapped.load(std::memory_order_acquire))std::this_thread::yield();
            active.fetch_sub(1,std::memory_order_acq_rel);
        })==R::ran);
        local.seal();check(local.retired());
    };
    std::thread a(independent),b(independent);a.join();b.join();
    check(active==0 && overlapped);
    std::cout<<"SINGLE_SPACE_GATE_PASS 20000 owner 80000 foreign 20000 nested 64 replacement\n";
}
