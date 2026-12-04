#pragma once
#include "PhysicalReservationLedgerV1.hpp"
#include <cstdlib>
#include <exception>
#include <type_traits>

namespace atto_reservation_v1 {
struct MallocBacking {
    static void* allocate(std::size_t n) noexcept { return std::malloc(n); }
    static void release(void* p, std::size_t) noexcept { std::free(p); }
};
// Trusted synchronous native backing adapter. Owner must outlive all handles;
// no raw backing or refund receipt escapes. Charges requested bytes, not RSS.
// Allocator callbacks must be noexcept, non-reentrant, and actually free on release.
template<std::size_t N, class Allocator=MallocBacking>
class BudgetedBacking final {
    static_assert(sizeof(std::size_t)<=sizeof(std::uint64_t));
    static_assert(noexcept(Allocator::allocate(std::size_t{})));
    static_assert(noexcept(Allocator::release(nullptr,std::size_t{})));
    using R=typename Ledger<N>::Receipt;
    struct Entry { void* ptr=nullptr; std::size_t bytes=0; std::uint64_t generation=1; std::optional<R> receipt; };
    Ledger<N> ledger_;
    std::array<Entry,N> slots_{};
    mutable std::mutex gate_;
    static constexpr auto max=std::numeric_limits<std::uint64_t>::max();
    void refund(R& r) { if(!ledger_.acknowledge_reclaim(r)) std::terminate(); }
    void reclaim(Entry& e) {
        Allocator::release(e.ptr,e.bytes); // backing released before accounting credit
        e.ptr=nullptr; e.bytes=0;
        refund(*e.receipt); e.receipt.reset(); ++e.generation;
    }
public:
    class Handle final {
        friend class BudgetedBacking;
        const BudgetedBacking* owner_;
        std::size_t slot_;
        std::uint64_t generation_;
        Handle(const BudgetedBacking* o,std::size_t s,std::uint64_t g) noexcept:owner_(o),slot_(s),generation_(g){}
    };
    explicit BudgetedBacking(std::uint64_t cap):ledger_(cap){}
    BudgetedBacking(const BudgetedBacking&)=delete;
    BudgetedBacking& operator=(const BudgetedBacking&)=delete;
    ~BudgetedBacking(){for(auto& e:slots_)if(e.ptr)reclaim(e);}
    [[nodiscard]] std::optional<Handle> allocate(std::size_t bytes){
        std::lock_guard lock(gate_);
        std::size_t i=0; while(i<N&&(slots_[i].ptr||slots_[i].generation==max))++i;
        if(i==N)return std::nullopt;
        auto r=ledger_.reserve(bytes); if(!r)return std::nullopt;
        auto* p=Allocator::allocate(bytes);
        if(!p){refund(*r);return std::nullopt;}
        auto& e=slots_[i]; e.ptr=p; e.bytes=bytes; e.receipt.emplace(std::move(*r));
        return Handle(this,i,e.generation);
    }
    [[nodiscard]] bool release(Handle h){
        std::lock_guard lock(gate_);
        if(h.owner_!=this||h.slot_>=N)return false;
        auto& e=slots_[h.slot_]; if(!e.ptr||e.generation!=h.generation_)return false;
        reclaim(e);return true;
    }
    std::uint64_t used()const{std::lock_guard lock(gate_);return ledger_.used();}
};
}
