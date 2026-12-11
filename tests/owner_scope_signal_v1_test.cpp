#include "OwnerScopeSignalV1.hpp"
#include <atomic>
#include <cassert>
#include <iostream>
#include <thread>
#include <type_traits>
using oreslang::dop::mir::OwnerScopeSignalV1;
int main() {
    static_assert(!std::is_copy_constructible_v<OwnerScopeSignalV1>);
    static_assert(!std::is_move_constructible_v<OwnerScopeSignalV1>);
    unsigned admission_first = 0, cancellation_first = 0;
    for (unsigned i = 0; i < 512; ++i) {
        OwnerScopeSignalV1 s;
        auto h = s.handle();
        std::atomic<bool> go{false};
        bool accepted = false;
        bool signalled = false;
        std::thread a([&] { while (!go.load()) std::this_thread::yield(); if (i%2==0) std::this_thread::yield(); accepted = s.admits(); });
        std::thread b([&] { while (!go.load()) std::this_thread::yield(); if (i%2!=0) std::this_thread::yield(); signalled = h.cancel(); });
        go.store(true); a.join(); b.join();
        assert(signalled && !s.admits() && !h.cancel());
        accepted ? ++admission_first : ++cancellation_first;
        s.finish(); assert(!s.admits() && !h.cancel());
        OwnerScopeSignalV1 replacement; assert(replacement.admits() && !h.cancel());
    }
    for (unsigned i = 0; i < 512; ++i) {
        OwnerScopeSignalV1 s;
        auto h = s.handle();
        std::atomic<bool> go{false};
        std::thread a([&] { while (!go.load()) std::this_thread::yield(); s.finish(); });
        std::thread b([&] { while (!go.load()) std::this_thread::yield(); (void)h.cancel(); });
        go.store(true); a.join(); b.join();
        assert(!s.admits() && !h.cancel());
    }
    for (unsigned i=0; i<128; ++i) {
        auto old=[] { OwnerScopeSignalV1 s; return s.handle(); }();
        OwnerScopeSignalV1 fresh; assert(!old.cancel() && fresh.admits());
    }
    std::cout << "admission_vs_signal=512 signal_vs_exit=512 stale_destroyed=128 admission_first=" << admission_first << " cancellation_first=" << cancellation_first << '\n';
}
