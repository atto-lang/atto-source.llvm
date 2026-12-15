#include "NativePubSubSlotLedger.hpp"
#include <cstdlib>
#include <iostream>
#include <new>

// Thread-local, disabled except during the one operation under test.
static thread_local int fail_after = -1;
__attribute__((noinline)) void* operator new(std::size_t n) {
    if (fail_after == 0) throw std::bad_alloc();
    if (fail_after > 0) --fail_after;
    if (auto p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
__attribute__((noinline)) void operator delete(void* p) noexcept { std::free(p); }
__attribute__((noinline)) void operator delete(void* p, std::size_t) noexcept { std::free(p); }
using oreslang::runtime::detail::NativePubSubSlotLedger;
static void check(bool b) { if (!b) throw std::logic_error("allocation invariant"); }
int main() {
    for(int i=0;i<128;++i) {
        NativePubSubSlotLedger ledger(2,3);
        auto a=NativePubSubSlotLedger::make_owner(), b=NativePubSubSlotLedger::make_owner();
        auto live=ledger.reserve(b,2,1,1);
        for(int point=0;point<2;++point) {
            bool failed=false;
            fail_after=point;
            try { (void)ledger.reserve(a,1,1,2); }
            catch(const std::bad_alloc&) { failed=true; }
            fail_after=-1;
            check(failed && ledger.used()==1);
            auto retry=ledger.reserve(a,1,1,2);
            check(ledger.used()==3 && ledger.release(a,retry) && ledger.used()==1);
        }
        bool failed=false;
        fail_after=0;
        try { (void)ledger.reserve(a,2,1,2); }
        catch(const std::bad_alloc&) { failed=true; }
        fail_after=-1;
        check(failed && ledger.used()==1);
        auto retry=ledger.reserve(a,2,1,2);
        check(ledger.used()==3 && ledger.release(a,retry));
        check(ledger.release(b,live) && ledger.used()==0);
    }
    std::cout << "ALLOCATION_PASS receipt_insert_failures=256 actor_insert_failures=128 successful_retries=384\n";
}
