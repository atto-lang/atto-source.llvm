#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <exception>
namespace atto_cbc_v1 {
// Fixed two-level hierarchy. One gate linearizes every charge dimension.
// Trusted callers must relinquish backing before retirement. Transfers require
// external synchronization of the backing owner and all provider operations.
// Ledger must outlive all receipts. No implicit refund or dynamic allocation.
template<std::size_t Pools, std::size_t Children, std::size_t Slots>
class HierarchicalLedger final {
    static_assert(Pools && Children && Slots);
public:
    using Counts=std::array<std::uint64_t,Pools>;
    using ChildCounts=std::array<Counts,Children>;
    struct Snapshot { Counts root; ChildCounts child; bool operator==(const Snapshot&) const = default; };
    class Handle {
        friend class HierarchicalLedger;
        const HierarchicalLedger* owner_;
        std::size_t slot_;
        std::uint64_t gen_;
        Handle(const HierarchicalLedger* o,std::size_t s,std::uint64_t g):owner_(o),slot_(s),gen_(g){}
    };
private:
    static constexpr auto max_gen=std::numeric_limits<std::uint64_t>::max();
    struct Entry { Counts charge{}; std::size_t child=0; std::uint64_t gen=1; bool active=false; };
    const Counts root_cap_;
    const ChildCounts child_cap_;
    Snapshot used_{};
    std::array<Entry,Slots> slots_{};
    std::mutex gate_;
    Entry* lookup(const Handle& h) noexcept {
        if(h.owner_!=this || h.slot_>=Slots) return nullptr;
        auto& e=slots_[h.slot_]; return e.active && e.gen==h.gen_ ? &e : nullptr;
    }
    static bool fits(const Counts& cap,const Counts& used,const Counts& charge) noexcept {
        for(std::size_t p=0;p<Pools;++p) if(charge[p]>cap[p]-used[p]) return false;
        return true;
    }
    static void add(Counts& a,const Counts& b) noexcept { for(std::size_t p=0;p<Pools;++p) a[p]+=b[p]; }
    static void sub(Counts& a,const Counts& b) noexcept { for(std::size_t p=0;p<Pools;++p) a[p]-=b[p]; }
public:
    HierarchicalLedger(Counts root,ChildCounts child):root_cap_(root),child_cap_(child){}
    ~HierarchicalLedger() noexcept { for(const auto& e:slots_) if(e.active) std::terminate(); }
    Snapshot used(){std::lock_guard lock(gate_);return used_;}
    std::optional<Handle> reserve(std::size_t child,const Counts& charge){
        std::lock_guard lock(gate_);
        if(child>=Children || !fits(root_cap_,used_.root,charge) || !fits(child_cap_[child],used_.child[child],charge)) return std::nullopt;
        for(std::size_t i=0;i<Slots;++i){auto& e=slots_[i];if(e.active||e.gen==max_gen) continue;
            e.active=true;e.child=child;e.charge=charge;
            add(used_.root,charge);add(used_.child[child],charge);return Handle(this,i,e.gen);}
        return std::nullopt;
    }
    // Same-child transfer is rejected. Reserve one generation for retirement.
    std::optional<Handle> transfer(const Handle& h,std::size_t dst){
        std::lock_guard lock(gate_);auto e=lookup(h);
        if(!e || dst>=Children || dst==e->child || e->gen>=max_gen-1 || !fits(child_cap_[dst],used_.child[dst],e->charge)) return std::nullopt;
        sub(used_.child[e->child],e->charge);add(used_.child[dst],e->charge);e->child=dst;++e->gen;
        return Handle(this,h.slot_,e->gen);
    }
    bool retire(const Handle& h){
        std::lock_guard lock(gate_);auto e=lookup(h);if(!e) return false;
        sub(used_.root,e->charge);sub(used_.child[e->child],e->charge);e->active=false;e->charge={};++e->gen;return true;
    }
};
}
