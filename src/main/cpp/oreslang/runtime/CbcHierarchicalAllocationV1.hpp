#pragma once
#include "CbcHierarchicalLedgerV1.hpp"
#include <cstdlib>
#include <utility>
namespace atto_cbc_v1 {
// Synchronous trusted backing. Ledger/backing outlive allocation. No concurrent
// access to an allocation; borrowed pointers must not survive transfer or reset.
// Charges count requested payload, not allocator overhead. No provider I/O.
template<std::size_t Pools, std::size_t Children, std::size_t Slots, class Backing>
class HierarchicalAllocation final {
    using L=HierarchicalLedger<Pools,Children,Slots>;
    static_assert(noexcept(std::declval<Backing&>().allocate(std::size_t{})));
    static_assert(noexcept(std::declval<Backing&>().release(static_cast<void*>(nullptr))));
    L& ledger_; Backing& backing_;
    std::optional<typename L::Handle> receipt_;
    std::array<void*,Pools> ptrs_{};
    typename L::Counts sizes_{};
public:
    HierarchicalAllocation(L& ledger,Backing& backing,std::size_t child,const typename L::Counts& sizes)
        :ledger_(ledger),backing_(backing),sizes_(sizes) {
        for(auto n:sizes_) if(n>std::numeric_limits<std::size_t>::max()) return;
        receipt_=ledger_.reserve(child,sizes_);
        if(!receipt_) return;
        for(std::size_t p=0;p<Pools;++p) if(sizes_[p]){
            ptrs_[p]=backing_.allocate(static_cast<std::size_t>(sizes_[p]));
            if(!ptrs_[p]){reset();return;}
        }
    }
    HierarchicalAllocation(const HierarchicalAllocation&)=delete;
    HierarchicalAllocation& operator=(const HierarchicalAllocation&)=delete;
    HierarchicalAllocation(HierarchicalAllocation&& o) noexcept
        :ledger_(o.ledger_),backing_(o.backing_),receipt_(std::exchange(o.receipt_,std::nullopt)),
         ptrs_(std::exchange(o.ptrs_,{})),sizes_(o.sizes_) {}
    HierarchicalAllocation& operator=(HierarchicalAllocation&&)=delete;
    ~HierarchicalAllocation() noexcept {reset();}
    bool valid() const noexcept {return receipt_.has_value();}
    void* data(std::size_t p) const noexcept {return p<Pools?ptrs_[p]:nullptr;}
    bool transfer(std::size_t dst){
        if(!receipt_) return false;
        auto next=ledger_.transfer(*receipt_,dst);
        if(!next) return false;
        receipt_=next;
        return true;
    }
    void reset() noexcept {
        if(!receipt_) return;
        for(auto& p:ptrs_) if(p) backing_.release(std::exchange(p,nullptr));
        if(!ledger_.retire(*receipt_)) std::terminate();
        receipt_.reset();
    }
};
}
