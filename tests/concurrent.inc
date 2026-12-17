#include <atomic>
#include <thread>
#include <iostream>

static void check(bool ok) { if (!ok) throw std::runtime_error("capacity race invariant"); }
template<class A, class B> static void race(A a, B b) {
    std::atomic<int> ready{0};
    auto run = [&](auto f) { ready.fetch_add(1); while (ready.load() != 2) std::this_thread::yield(); f(); };
    std::thread left(run,a), right(run,b);
    left.join(); right.join();
}
static void capacity_races() {
    for (int n=0; n<100; ++n) {
        // Last slot versus last issuance number are separate admission guards.
        for (bool last_id : {false,true}) {
            L l("Start","End",last_id?2:1,last_id?1:3,{});
            L::H a,b;
            race([&]{a=l.open();},[&]{b=l.open();});
            check(bool(a)!=bool(b)); check(!l.open());
            check(l.abort(a?a:b));
            for (int i=0; i<(last_id?0:2); ++i) { auto h=l.open(); check(bool(h)&&l.abort(h)); }
            check(!l.open());
        }
        for (bool full : {false,true}) {
            L l("Start","End",full?1:2,3,{});
            auto old=l.open(); check(bool(old));
            L::H fresh; bool settled=false;
            race([&]{fresh=l.open();},[&]{settled=l.abort(old);});
            check(settled && !l.abort(old));
            if (!full) check(bool(fresh));
            // Both legal serial orders at full capacity, with exact residual budget.
            if (fresh) check(l.abort(fresh));
            for (int i=0; i<(fresh?1:2); ++i) { auto h=l.open(); check(bool(h)&&l.abort(h)); }
            check(!l.open());
        }
    }
    std::cout << "PASS capacity races=400 HOST_ONLY\n";
}
