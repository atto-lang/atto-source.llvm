#include "OwnerScopeSignalV1.hpp"
#include <cassert>
#include <atomic>
#include <iostream>
#include <thread>
#include <vector>
using oreslang::dop::mir::OwnerScopeSignalV1;
int main() {
    unsigned before=0, after=0;
    for (unsigned i=0; i<512; ++i) {
        OwnerScopeSignalV1 root, unrelated;
        OwnerScopeSignalV1 child(&root), grandchild(&child);
        auto h=root.handle(); std::atomic<bool> go{false}; bool accepted=false;
        std::thread a([&]{while(!go.load())std::this_thread::yield(); if(i%2)std::this_thread::yield(); accepted=grandchild.admits();});
        std::thread b([&]{while(!go.load())std::this_thread::yield(); if(!(i%2))std::this_thread::yield(); assert(h.cancel());});
        go.store(true); a.join(); b.join();
        accepted ? ++before : ++after;
        assert(!root.admits() && !child.admits() && !grandchild.admits() && unrelated.admits());
        bool denied=false; try { OwnerScopeSignalV1 late(&grandchild); } catch(const std::logic_error&) {denied=true;}
        assert(denied);
    }
    for(unsigned i=0;i<512;++i) {
        OwnerScopeSignalV1 root; auto h=root.handle(); std::atomic<bool> go{false};
        std::unique_ptr<OwnerScopeSignalV1> child;
        std::thread a([&]{while(!go.load())std::this_thread::yield();try {child=std::make_unique<OwnerScopeSignalV1>(&root);}catch(const std::logic_error&) {}});
        std::thread b([&]{while(!go.load())std::this_thread::yield();assert(h.cancel());});
        go.store(true);a.join();b.join(); if(child)assert(!child->admits());
    }
    for(unsigned i=0;i<128;++i) {
        auto parent=std::make_unique<OwnerScopeSignalV1>(); auto old=parent->handle();
        OwnerScopeSignalV1 child(parent.get()); parent.reset();
        assert(!child.admits() && !old.cancel()); OwnerScopeSignalV1 fresh; assert(fresh.admits());
    }
    std::vector<std::unique_ptr<OwnerScopeSignalV1>> chain;
    chain.push_back(std::make_unique<OwnerScopeSignalV1>());
    for(unsigned i=1;i<64;++i)chain.push_back(std::make_unique<OwnerScopeSignalV1>(chain.back().get()));
    assert(chain.back()->admits()); bool limit=false;
    try {OwnerScopeSignalV1 excess(chain.back().get());}catch(const std::logic_error&){limit=true;}
    assert(limit && chain.front()->handle().cancel()); for(auto& s:chain)assert(!s->admits());
    std::cout<<"nested_admit_races=512 construction_races=512 destroyed_parent=128 depth=64 admission_first="<<before<<" cancellation_first="<<after<<'\n';
}
