#include "oreslang/runtime/HungryCarrier.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace oreslang::runtime;

struct State {
    std::atomic<int> callbacks{0};
};
static ActorStep handle(void* raw, ActorMessage, bool, std::int64_t) noexcept {
    static_cast<State*>(raw)->callbacks.fetch_add(1, std::memory_order_relaxed);
    return {};
}
static std::int64_t broker(void*, std::int64_t value, const std::atomic<bool>&) noexcept {
    return value;
}
static void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
static void expect_start_denied(HungryCarrier& carrier) {
    bool denied = false;
    try { carrier.start(); }
    catch (const std::logic_error&) { denied = true; }
    check(denied, "TERMINAL_START_NOT_REJECTED");
}
static void expect_lane_denied(HungryCarrier& carrier) {
    bool denied = false;
    try { (void)carrier.register_spsc_producer(); }
    catch (const std::logic_error&) { denied = true; }
    check(denied, "TERMINAL_LANE_NOT_REJECTED");
}
static void verify_retired(HungryCarrier& carrier, ActorHeapIdentity owner, State& state) {
    const auto proof = carrier.retirement_proof();
    check(proof.has_value() && proof->owner() == owner, "retirement proof changed");
    check(!carrier.producer_handle().try_send({1, 1}), "retired carrier accepted work");
    const auto stats = carrier.stats();
    check(stats.accepted == 0 && stats.completed == 0 && stats.abandoned_on_stop == 0,
          "empty carrier accounting changed");
    check(state.callbacks.load() == 0, "terminal carrier executed a guest callback");
}
int main() {
    try {
        for (std::uint64_t round = 1; round <= 32; ++round) {
            for (int scenario = 0; scenario < 3; ++scenario) {
                State state;
                const ActorHeapIdentity owner{90, static_cast<std::uint64_t>(scenario), round};
                HungryCarrier::Options options{};
                options.heap_owner = owner;
                HungryCarrier carrier(&state, handle, nullptr, broker, options);
                check(!carrier.retirement_proof().has_value(), "proof before join");
                check(!carrier.producer_handle().try_send({1, 1}), "admission before start");
                if (scenario == 0) {
                    carrier.join(); // retirement before first startup
                    verify_retired(carrier, owner, state);
                    expect_start_denied(carrier);
                    expect_lane_denied(carrier);
                } else if (scenario == 1) {
                    carrier.request_stop(); // terminal STOP before first startup
                    check(!carrier.retirement_proof().has_value(), "proof before physical join");
                    expect_start_denied(carrier);
                    expect_lane_denied(carrier);
                    carrier.join();
                } else {
                    (void)carrier.register_spsc_producer(); // positive pre-start lane control
                    carrier.start(); // positive startup control
                    check(!carrier.retirement_proof().has_value(), "proof before live join");
                    carrier.join();
                    expect_start_denied(carrier);
                    expect_lane_denied(carrier);
                }
                verify_retired(carrier, owner, state);
                carrier.join();
                verify_retired(carrier, owner, state);
            }
        }
        std::cout << "HUNGRY_TERMINAL_LIFECYCLE_PASS rounds=32 scenarios=96\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "HUNGRY_TERMINAL_LIFECYCLE_FAIL " << e.what() << "\n";
        return EXIT_FAILURE;
    }
}
