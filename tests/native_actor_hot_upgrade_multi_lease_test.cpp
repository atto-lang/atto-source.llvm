// Host-only regression: lease owners stand for turns, suspended frames,
// callbacks and FFI users. This does not wire compiler or scheduler leases.
#include "oreslang/runtime/NativeActorHotUpgradeGate.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

using namespace oreslang::runtime;
using Gate = NativeActorHotUpgradeGate<std::string>;

static void check(bool result, const char* why) {
    if (!result) throw std::runtime_error(why);
}
template<class F> static void denied(F&& f) {
    bool refused = false;
    try { f(); } catch (const std::logic_error&) { refused = true; }
    check(refused, "expected admission denial");
}
static Gate::Shape shape(Gate::Kind k) {
    return {k, "message-v1", "state-v1", "shared-v1", "cap-v1"};
}

static void history(Gate::Kind kind, const std::array<unsigned, 4>& order,
                    unsigned scenario, std::uint64_t serial) {
    const ActorHeapIdentity id{81, serial, 1};
    std::atomic<unsigned> old_reclaims{0}, new_reclaims{0}, rejected{0};
    Gate gate(id, shape(kind), "old", [&] { ++old_reclaims; });
    std::array<std::optional<Gate::Pin>, 4> leases;
    for (auto& lease : leases) lease.emplace(gate.pin(id));
    auto ticket = gate.freeze(id, 1);
    denied([&] { (void)gate.pin(id); });
    if (scenario == 1) {
        // An aborted attempt cannot later authorize a second freeze at the
        // same code revision. Keep all physical users through the retry.
        gate.abort(ticket);
        auto retry = gate.freeze(id, 1);
        denied([&] { gate.abort(ticket); });
        ticket = std::move(retry);
    }
    // scenario 2 models terminal STOP while physical users still exist.
    if (scenario == 2) gate.close();
    for (unsigned i = 0; i < order.size(); ++i) {
        const auto index = order[i];
        check(old_reclaims == 0, "old code reclaimed before last physical lease");
        if (scenario != 2) {
            check(!gate.quiesced(ticket), "false quiescence with remaining users");
            denied([&] {
                (void)gate.promote(ticket, shape(kind), "rejected",
                                   [&] { ++rejected; });
            });
            check(rejected == i + 1, "rejected candidate cleanup count");
        }
        denied([&] { (void)gate.pin(id); });
        // A distinct carrier owns the physical release. Intent to cancel
        // alone is not release; only the actual Pin lifetime ends here.
        std::thread carrier([pin = std::move(*leases[index])]() mutable {
            check(pin.code() == "old" && pin.descriptor().revision == 1,
                  "live user observed replacement revision");
            pin.close();
            pin.close(); // move-only RAII close is idempotent.
        });
        carrier.join();
        leases[index].reset();
        if (i + 1 < order.size())
            check(old_reclaims == 0, "partial release reclaimed old code");
    }
    if (scenario == 2) {
        check(old_reclaims == 1 && rejected == 0, "terminal drain accounting");
        denied([&] { (void)gate.pin(id); });
        return;
    }
    check(old_reclaims == 0 && gate.quiesced(ticket), "final quiescence");
    check(gate.promote(ticket, shape(kind), "new",
                       [&] { ++new_reclaims; }).revision == 2,
          "publication after final release");
    check(old_reclaims == 1 && rejected == 4, "old revision cleanup count");
    auto next = gate.pin(id);
    check(next.code() == "new" && next.descriptor().revision == 2,
          "new admission revision");
    next.close();
    auto rollback = gate.freeze(id, 2);
    check(gate.promote(rollback, shape(kind), "old",
                       [&] { ++new_reclaims; }).revision == 3,
          "rollback reused a generation");
    check(new_reclaims == 1, "replacement image not retired");
    auto restored = gate.pin(id);
    check(restored.code() == "old" && restored.descriptor().revision == 3,
          "rollback did not retain fresh revision");
    gate.close();
    check(new_reclaims == 1, "closed actor reclaimed live rollback image");
    restored.close();
    check(new_reclaims == 2, "rollback image final cleanup");
}
int main() {
    std::uint64_t histories = 0;
    for (auto kind : {Gate::Kind::trusted_shared, Gate::Kind::trusted_private,
                      Gate::Kind::untrusted}) {
        std::array<unsigned, 4> order{0, 1, 2, 3};
        do {
            for (unsigned scenario = 0; scenario < 3; ++scenario)
                history(kind, order, scenario, ++histories);
        } while (std::next_permutation(order.begin(), order.end()));
    }
    check(histories == 216, "incomplete lease release order inventory");
    std::printf("MULTI_LEASE_RETIREMENT_PASS histories=%llu releases=864 rejected=576\n",
                static_cast<unsigned long long>(histories));
}
