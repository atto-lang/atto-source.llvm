#include "SupervisorMiddlewarePolicySlot.hpp"
#include <cstdlib>
#include <iostream>
#include <map>
#include <vector>
using oreslang::runtime::SupervisorMiddlewarePolicySlot;
static void require(bool ok) { if (!ok) std::abort(); }
using Id=std::int64_t;
static auto snap(Id value) { return std::make_shared<const Id>(value); }
template<std::size_t G, std::size_t P>
static std::size_t exhaustive() {
    using Slot=SupervisorMiddlewarePolicySlot<Id,G,P>;
    std::size_t checks=0;
    constexpr unsigned total=46656; // six operations, six positions
    for (unsigned seq=0;seq<total;++seq) {
        Slot slot(42,1,snap(1));
        std::map<Id,Id> live;
        std::array<std::optional<typename Slot::Receipt>,2> held{};
        Id gen=1; bool sealed=false; unsigned code=seq;
        for (unsigned pos=0;pos<6;++pos,code/=6) {
            unsigned op=code%6;
            if (op<2) {
                if (!held[op]) {
                    bool expected=!sealed && live.size()<P;
                    held[op]=slot.acquire(); require(bool(held[op])==expected);
                    if (expected) live.emplace(held[op]->serial,gen);
                }
            } else if (op<4) {
                auto& r=held[op-2];
                if (r) {
                    require(!slot.release_after_cleanup({43,r->generation,r->serial}));
                    require(!slot.release_after_cleanup({42,r->generation+1,r->serial}));
                    require(slot.release_after_cleanup(*r)); live.erase(r->serial);
                    require(!slot.release_after_cleanup(*r)); require(!slot.policy(*r)); r.reset();
                }
            } else if (op==4) {
                std::map<Id,bool> pinned;
                for (auto [serial,g]:live) { (void)serial; pinned[g]=true; }
                const bool expected=!sealed && pinned.size()<G;
                require(!slot.publish(gen-1,snap(gen+1)));
                require(slot.publish(gen,snap(gen+1))==expected); if(expected) ++gen;
            } else { slot.seal(); sealed=true; }
            std::map<Id,bool> retained;
            if(!sealed) retained[gen]=true;
            for(auto [serial,g]:live) { (void)serial; retained[g]=true; }
            require(slot.generation()==gen && slot.sealed()==sealed);
            require(slot.active_pins()==live.size() && slot.retained()==retained.size());
            require(slot.drained()==(sealed&&live.empty()));
            for(Id g=1;g<=gen;++g) require(slot.retains(g)==(retained.count(g)!=0));
            for(const auto& r:held) if(r) { auto p=slot.policy(*r); require(p && *p==r->generation); }
            ++checks;
        }
    }
    return checks;
}
static void receipt_reuse_and_retention() {
    using Slot=SupervisorMiddlewarePolicySlot<Id,2,2>;
    auto initial=snap(1);
    std::weak_ptr<const Id> weak=initial;
    Slot slot(9,1,initial);
    initial.reset();
    std::vector<Slot::Receipt> stale;
    for (Id i=1;i<=512;++i) {
        auto r=slot.acquire(); require(bool(r));
        require(r->serial==i && r->generation==1);
        for (auto previous:stale) {
            require(!slot.release_after_cleanup(previous));
            require(!slot.policy(previous));
        }
        require(slot.active_pins()==1 && slot.policy(*r));
        require(slot.release_after_cleanup(*r)); stale.push_back(*r);
    }
    auto old=slot.acquire(); require(bool(old));
    Slot foreign(10,1,snap(1));
    auto foreignPin=foreign.acquire(); require(bool(foreignPin));
    require(!foreign.release_after_cleanup(*old) && !foreign.policy(*old));
    require(!slot.release_after_cleanup(*foreignPin) && !slot.policy(*foreignPin));
    require(foreign.release_after_cleanup(*foreignPin));
    auto retained=slot.policy(*old); require(retained && !weak.expired());
    require(slot.publish(1,snap(2))); slot.seal();
    require(slot.retains(1) && !slot.drained());
    require(slot.release_after_cleanup(*old));
    require(slot.drained() && !slot.retains(1));
    // A separate trusted snapshot reference survives slot drain: no unload claim.
    require(!weak.expired()); retained.reset(); require(weak.expired());
    std::cout << "PASS 130816 stale receipt replays plus snapshot lifetime checks\n";
}
int main() {
    receipt_reuse_and_retention();
    using Slot=SupervisorMiddlewarePolicySlot<Id,2,2>;
    Slot slot(9,std::numeric_limits<Id>::max(),snap(1));
    require(!slot.publish(slot.generation(),snap(2)));
    auto a=slot.acquire(); require(bool(a)); slot.seal(); require(!slot.drained());
    require(!slot.acquire()); require(slot.release_after_cleanup(*a)); require(slot.drained());
    std::size_t n=exhaustive<1,1>()+exhaustive<1,2>()+exhaustive<2,1>()+exhaustive<2,2>();
    require(n==1119744); std::cout << "PASS " << n << " bounded operation prefixes\n";
}
