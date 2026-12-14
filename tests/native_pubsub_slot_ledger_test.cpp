#include "NativePubSubSlotLedger.hpp"
#include <iostream>
#include <thread>
using oreslang::runtime::detail::NativePubSubSlotLedger;
static void check(bool b) { if (!b) throw std::logic_error("test invariant"); }
int main() {
    for (int i=0;i<256;++i) {
        NativePubSubSlotLedger a(2,3), b(2,3);
        auto x=NativePubSubSlotLedger::make_owner(), y=NativePubSubSlotLedger::make_owner();
        auto p=a.reserve(x,1,1,2), q=a.reserve(y,1,1,1), foreign=b.reserve(x,1,1,1);
        check(!a.release(x,foreign) && !a.release(y,p) && a.used()==3);
        bool refused=false;
        try { (void)a.reserve(x,2,1,1); } catch(const std::logic_error&) { refused=true; }
        check(refused && a.used()==3);
        bool first=false,second=false;
        std::thread t([&]{first=a.release(x,p);}), u([&]{second=a.release(x,p);});
        t.join();u.join();
        check(first!=second && a.used()==1 && !a.release(x,p));
        auto replacement=a.reserve(x,1,1,2);
        check(!a.release(x,p) && a.used()==3);
        check(a.release(y,q) && a.used()==2);
        check(a.release(x,replacement) && a.used()==0);
        check(b.release(x,foreign) && b.used()==0);
    }
    for(int i=0;i<256;++i) {
        NativePubSubSlotLedger a(1,4);
        auto x=NativePubSubSlotLedger::make_owner(), y=NativePubSubSlotLedger::make_owner();
        auto r=a.reserve(x,1,1,1);
        bool refused=false;
        try { (void)a.reserve(y,1,1,1); } catch(const std::logic_error&) { refused=true; }
        check(refused && a.used()==1);
        auto s=a.reserve(y,1,2,2);
        check(a.release(x,r) && a.release(y,s) && a.used()==0);
    }
    std::cout << "SLOT_RECEIPT_PASS release_races=256 slot_refusals=256 actor_refusals=256 foreign_and_replay_checks=1024\n";
}
