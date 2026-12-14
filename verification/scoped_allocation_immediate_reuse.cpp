// Actual synchronous host allocator and capacity-one ledger, not guest lowering.
#include "MultiPoolScopedAllocationV1.hpp"
#include <cstring>
#include <iostream>
#include <stdexcept>
using namespace atto_multi_pool_v1;
using L = Ledger<2, 1>;
void req(bool ok) { if (!ok) throw std::runtime_error("immediate reuse mismatch"); }
struct ObservedBacking {
    L& ledger;
    unsigned attempts = 0, allocated = 0, freed = 0, live = 0;
    bool fail_second = false;
    void* allocate(std::size_t n) noexcept {
        if (++attempts == 2 && fail_second) return nullptr;
        if (ledger.used() != L::Counts{8,8}) std::abort();
        void* p = std::malloc(n);
        if (p) { ++allocated; ++live; }
        return p;
    }
    void release(void* p) noexcept {
        // Credit MUST still be charged at physical free, even on rollback.
        if (!p || !live || ledger.used() != L::Counts{8,8}) std::abort();
        std::free(p); ++freed; --live;
    }
};
int main() {
    L ledger({8,8});
    unsigned normal = 0, rollback = 0, unwind = 0;
    for (unsigned i=0; i<256; ++i) {
        ObservedBacking a{ledger};
        a.fail_second = true;
        {
            ScopedAllocation<2,1,ObservedBacking> fail(ledger,a,{8,8});
            req(!fail.valid() && a.allocated==1 && a.freed==1 && a.live==0);
            req(ledger.used()==L::Counts{});
        }
        ++rollback;
        a.attempts=0; a.fail_second=false;
        {
            ScopedAllocation<2,1,ObservedBacking> first(ledger,a,{8,8});
            req(first.valid() && a.live==2 && ledger.used()==L::Counts{8,8});
            std::memset(first.data(0),0x42,8);
            std::memset(first.data(1),0x43,8);
            ScopedAllocation<2,1,ObservedBacking> denied(ledger,a,{0,0});
            req(!denied.valid() && a.live==2);
        }
        req(a.live==0 && a.allocated==a.freed && ledger.used()==L::Counts{});
        // Same frame, no intervening scheduler action, full capacity available.
        {
            ScopedAllocation<2,1,ObservedBacking> second(ledger,a,{8,8});
            req(second.valid() && a.live==2);
            std::memset(second.data(0),0x44,8);
            std::memset(second.data(1),0x45,8);
        }
        req(a.live==0 && a.allocated==a.freed && ledger.used()==L::Counts{});
        ++normal;
        try {
            ScopedAllocation<2,1,ObservedBacking> exceptional(ledger,a,{8,8});
            req(exceptional.valid() && a.live==2);
            throw 42;
        } catch (int value) { req(value==42); }
        req(a.live==0 && a.allocated==a.freed && ledger.used()==L::Counts{});
        ++unwind;
        {
            ScopedAllocation<2,1,ObservedBacking> after(ledger,a,{8,8});
            req(after.valid() && a.live==2);
        }
        req(a.live==0 && a.allocated==a.freed && ledger.used()==L::Counts{});
    }
    std::cout << "SCOPED_IMMEDIATE_REUSE_PASS normal=" << normal
              << " rollback=" << rollback << " unwind=" << unwind << "\n";
}
