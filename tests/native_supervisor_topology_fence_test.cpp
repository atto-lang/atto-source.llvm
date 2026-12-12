#include "oreslang/runtime/NativeSupervisorRegistry.hpp"
#include <atomic>
#include <iostream>
#include <thread>
using R = oreslang::runtime::NativeSupervisorRegistry;
using F = oreslang::runtime::SupervisorLifecycleFsm;
#define CHECK(x) do { if (!(x)) throw std::logic_error("failed: " #x); } while(false)
template<class Fn> void rejects(Fn fn) {
    bool denied=false;
    try { fn(); } catch(const std::logic_error&) { denied=true; }
    CHECK(denied);
}
int main() {
    R registry(42, 512, 512), foreign(43, 512, 512);
    auto root=registry.root(), a=registry.create_child(root), b=registry.create_child(root);
    auto c=registry.create_child(a), d=registry.create_child(a);
    auto g=registry.create_group(c,1);
    auto snapshot=registry.fence_subtree(a);
    CHECK(snapshot.phase==F::Phase::before_hook && snapshot.child_count==2);
    CHECK(snapshot.children[0].id==c.id() && snapshot.children[1].id==d.id());
    CHECK(snapshot.children[0].incarnation==1 && snapshot.children[1].incarnation==1);
    CHECK(registry.fence_subtree(a).revision==snapshot.revision);
    CHECK(!registry.topology_admissions_open(c) && registry.topology_admissions_open(b));
    rejects([&]{ registry.create_child(c); });
    rejects([&]{ registry.create_group(d,1); });
    rejects([&]{ registry.fence_subtree(foreign.root()); });
    CHECK(!g->closed()); // topology fence does not claim physical STOP
    auto sibling=registry.create_group(b,1); CHECK(!sibling->closed());
    g->close(); sibling->close();
    R wide(44, 512, 512);
    for(int i=0;i<65;++i) wide.create_child(wide.root());
    rejects([&]{ wide.fence_subtree(wide.root()); });
    CHECK(wide.topology_admissions_open(wide.root())); // failure atomic
    for(int i=0;i<128;++i) {
        R race(45, 8, 8);
        auto r=race.root();
        std::atomic<bool> go{false}, admitted{false}, denied{false};
        std::thread creator([&]{
            while(!go.load(std::memory_order_acquire)) std::this_thread::yield();
            try { (void)race.create_child(r); admitted.store(true); }
            catch(const std::logic_error&) { denied.store(true); }
        });
        go.store(true,std::memory_order_release);
        auto frozen=race.fence_subtree(r);
        creator.join();
        CHECK(admitted.load()!=denied.load());
        CHECK(frozen.child_count==(admitted.load()?1u:0u));
        CHECK(race.child_ids(r).size()==frozen.child_count);
        rejects([&]{race.create_child(r);});
        rejects([&]{race.create_group(r,1);});
    }
    std::cout << "TOPOLOGY_FENCE_PASS races=128\n";
}
