#include "SharedSpaceGate.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>
using oreslang::runtime::SharedSpaceGate;
using R=SharedSpaceGate::Result;
static void check(bool b){if(!b)std::abort();}
int main(){
    auto root=SharedSpaceGate::create_root_on_owner();
    const auto a=root,b=root;
    check(a.same_space(b));
    auto distinct=SharedSpaceGate::create_root_on_owner();
    check(!a.same_space(distinct));
    std::atomic<unsigned> calls{0},denials{0};
    std::vector<std::thread> workers;
    for(unsigned t=0;t<4;++t)workers.emplace_back([&,view=b]{
        for(unsigned i=0;i<10000;++i){
            check(view.try_run([&]{++calls;})==R::foreign);++denials;
        }
    });
    for(unsigned i=0;i<10000;++i){
        check(a.try_run([&]{++calls;check(b.try_run([&]{++calls;})==R::busy);})==R::ran);
    }
    for(auto& t:workers)t.join();
    check(calls==10000&&denials==40000);
    try{a.try_run([]{throw std::runtime_error("fault");});check(false);}
    catch(const std::runtime_error&){}
    check(b.try_run([]{})==R::ran);
    check(a.try_run([&]{b.seal();check(!root.retired());check(b.try_run([]{})==R::closed);})==R::ran);
    check(a.retired()&&b.retired()&&root.try_run([]{})==R::closed);
    check(distinct.try_run([]{})==R::ran);
    // The callback destroys its own last view; the physical gate is pinned.
    std::optional<SharedSpaceGate> last(SharedSpaceGate::create_root_on_owner());
    check(last->try_run([&]{last.reset();})==R::ran);check(!last);
    // A root is not needed after views are distributed, but owner identity
    // must survive the original thread lifetime.
    std::optional<SharedSpaceGate> orphan;
    std::thread original([&]{auto r=SharedSpaceGate::create_root_on_owner();orphan.emplace(r);});original.join();
    for(unsigned i=0;i<64;++i){std::thread t([&]{check(orphan->try_run([]{})==R::foreign);});t.join();}
    orphan->seal();check(orphan->retired());
    // Distinct roots can run concurrently on independent lanes.
    std::atomic<unsigned> ready{0};
    auto independent=[&]{auto r=SharedSpaceGate::create_root_on_owner();auto view=r;
        check(view.try_run([&]{ready.fetch_add(1);while(ready.load()!=2)std::this_thread::yield();})==R::ran);};
    std::thread x(independent),y(independent);x.join();y.join();
    std::cout<<"SHARED_SPACE_GATE_PASS owner=10000 nested=10000 foreign=40000 replacement=64\n";
}
