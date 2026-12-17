#include "SharedSpaceDispatch.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <thread>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
static void check(bool b){if(!b)std::abort();}
template<class F> static void rejected(F&& f){try{f();check(false);}catch(const std::logic_error&) {}}
int main(){
    auto root=SharedSpaceGate::create_root_on_owner();
    SharedSpaceDispatch a(root),b(root),unbound;
    a.validate_wait(0ms);unbound.validate_wait(5ms);
    rejected([&]{a.validate_wait(1ms);});rejected([&]{unbound.validate_wait(-1ms);});
    unsigned turns=0,mutations=0;
    for(unsigned i=0;i<10000;++i){
        check(a.run([&]{
            rejected([&]{b.run([&]{++mutations;});});
            rejected([&]{SharedSpaceDispatch extra(root);});
            ++turns;return true;
        }));
        check(b.run([]{return 42;})==42);
    }
    check(turns==10000&&mutations==0);
    std::atomic<unsigned> denies{0};
    std::thread foreign([&]{
        rejected([&]{SharedSpaceDispatch extra(root);});++denies;
        for(unsigned i=0;i<10000;++i){rejected([&]{b.run([&]{++mutations;});});++denies;}
    });foreign.join();check(denies==10001&&mutations==0);
    try{a.run([]{throw std::runtime_error("callback");});check(false);}catch(const std::runtime_error&){}
    b.run([&]{++mutations;});check(mutations==1);
    root.seal();check(root.retired());
    rejected([&]{a.run([&]{++mutations;});});
    rejected([&]{SharedSpaceDispatch extra(root);});check(mutations==1);
    unbound.run([&]{++mutations;});check(mutations==2);
    std::cout<<"SHARED_DISPATCH_PASS turns=10000 nested=10000 foreign=10000\n";
}
