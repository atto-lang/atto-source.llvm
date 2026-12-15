// Real native host arbiter. No source compiler/guest claim.
#include "oreslang/runtime/NativeSelectArbiter.hpp"
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
using oreslang::runtime::NativeSelectArbiter;
static void need(bool v) { if (!v) std::abort(); }
struct Capture {
    std::function<void()> release;
    explicit Capture(std::function<void()> f) : release(std::move(f)) {}
    ~Capture() { release(); }
};
int main() {
    bool inspect = true;
    int releases = 0, called = 0, losing_calls = 0;
    NativeSelectArbiter<3> select;
    auto winner = select.register_case(0);
    auto loser = select.register_case(1);
    auto late = select.register_case(2);
    auto held = std::make_shared<Capture>([&] {
        if (inspect) {
            // Destruction under the arbiter mutex would deadlock here.
            need(select.winner() == 0);
            need(!select.cancel());
            ++releases;
        }
    });
    std::weak_ptr<Capture> weak = held;
    auto cancel = select.cancellation_handle();
    winner.arm([held, cancel, &called] { ++called; (void)cancel; });
    held.reset();
    loser.arm([&] { ++losing_calls; throw 41; });
    need(!winner.try_win_if([] { return false; }));
    need(!weak.expired() && releases == 0);
    try {
        (void)winner.try_win_if([]() -> bool { throw 7; });
        std::abort();
    } catch (int error) { need(error == 7); }
    need(!weak.expired() && releases == 0);
    need(winner.try_win());
    // Distinct baseline failure code: pre-fix winner revoker retains its capture.
    if (!weak.expired()) { inspect = false; std::cerr << "WINNER_CAPTURE_RETAINED\n"; return 17; }
    need(releases == 1 && called == 0 && losing_calls == 1);
    need(select.has_cleanup_failure());
    try {
        std::rethrow_exception(select.cleanup_failure());
    } catch (int error) { need(error == 41); }
    late.arm([&] { ++losing_calls; });
    need(losing_calls == 2 && select.unarmed_loser_count() == 0);
    need(!cancel.cancel() && !loser.try_win() && !late.try_win());
    // Already-won arm must drop the capture without invoking the revoker.
    auto another = std::make_shared<int>(9);
    std::weak_ptr<int> another_weak = another;
    winner.arm([another, &called] { ++called; });
    another.reset();
    need(another_weak.expired() && called == 0);
    std::cout << "NATIVE_SELECT_WINNER_CAPTURE_PASS\n";
}
