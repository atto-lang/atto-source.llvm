#include "ProtocolSessionLedgerV1.hpp"
#include <atomic>
#include <iostream>
#include <thread>
using L = oreslang::runtime::ProtocolSessionLedgerV1;
struct Opened {}; struct Closed {};
static void check(bool ok) { if (!ok) throw std::runtime_error("ledger race invariant"); }
static L make() {
    return L("Unopened", "Closed", 2, 2, {{"Unopened","Open","Opened",typeid(Opened)}, {"Opened","Close","Closed",typeid(Closed)}});
}
template<class A, class B> static void race(A a, B b) {
    std::atomic<bool> go{false};
    std::thread left([&] { while (!go.load()) std::this_thread::yield(); a(); });
    std::thread right([&] { while (!go.load()) std::this_thread::yield(); b(); });
    go = true; left.join(); right.join();
}
int main() {
    for (int i=0; i<200; ++i) {
        auto l=make(); auto p=l.prepare(l.open(),"Open"); check(l.admit(p));
        bool committed=false; auto outcome=L::Cancellation::rejected;
        race([&]{committed=l.commit(p);},[&]{outcome=l.cancel_outcome(p);});
        check(outcome==(committed?L::Cancellation::committed:L::Cancellation::outcome_unknown));
        check(!l.reply(p,typeid(Opened)));
        auto r=make(); auto q=r.prepare(r.open(),"Open"); check(r.admit(q)&&r.commit(q));
        L::H reply; bool restarted=false;
        race([&]{reply=r.reply(q,typeid(Opened));},[&]{restarted=r.restart();});
        check(restarted); if(reply)check(!r.prepare(reply,"Close"));
        check(!r.reply(q,typeid(Opened))); auto fresh=r.open(); check(bool(r.prepare(fresh,"Open")));
    }
    std::cout<<"PASS C++ commit/cancel and restart/reply: 400 races HOST_ONLY\n";
}
