#include "ActorHotUpgradeGate.hpp"
#include <cstdlib>
#include <iostream>
#include <thread>

using oreslang::runtime::ActorHotUpgradeGate;

static ActorHotUpgradeGate::Image image(char code) {
    return {std::string(64, code), std::string(64, '1'),
            std::string(64, '2'), std::string(64, '3')};
}
static void check(bool ok, const char* message) {
    if (!ok) { std::cerr << message << '\n'; std::abort(); }
}
template<class F> static void rejected(F operation) {
    try { operation(); }
    catch (const std::logic_error&) { return; }
    check(false, "stale or closed candidate accepted");
}
int main() {
    for (int round = 0; round < 128; ++round) {
        ActorHotUpgradeGate gate(42, image('a')), sibling(42, image('a'));
        auto stale = gate.pin();
        stale.close();
        auto current = gate.pin();
        check(stale.epoch() == current.epoch(), "not same generation");
        auto abandoned = gate.prepare(image('b'));
        gate.abort(abandoned);
        auto candidate = gate.prepare(image('b'));
        rejected([&] { (void) gate.publish(abandoned); });
        rejected([&] { gate.abort(abandoned); });
        check(gate.frozen(), "stale abort changed freeze");
        check(!sibling.permits(current), "foreign lease accepted");
        auto other = sibling.prepare(image('b'));
        rejected([&] { (void) gate.publish(other); });
        std::thread duplicate([&] { for (int i = 0; i < 64; ++i) stale.close(); });
        std::thread publisher([&] {
            for (int i = 0; i < 64; ++i)
                check(!gate.publish(candidate), "premature publication");
        });
        duplicate.join();
        publisher.join();
        check(gate.pins() == 1 && gate.permits(current), "duplicate released current lease");
        check(!gate.permits(stale), "stale lease regained authority");
        current.close();
        check(gate.publish(candidate), "drained publication rejected");
        check(gate.epoch() == 2 && gate.actor_id() == 42, "wrong committed identity");
        check(sibling.epoch() == 1 && sibling.image().code_sha256 == image('a').code_sha256,
              "sibling changed");
        auto pending = gate.pin();
        auto next = gate.prepare(image('c'));
        gate.close();
        rejected([&] { (void) gate.publish(next); });
        rejected([&] { (void) gate.pin(); });
        check(!gate.retired(), "STOP retired outstanding lease");
        pending.close();
        check(gate.retired(), "STOP failed to retire drained gate");
        check(gate.image().code_sha256 == image('b').code_sha256, "STOP published candidate");
    }
    {
        ActorHotUpgradeGate gate(1, image('a'));
        { auto abandoned = gate.prepare(image('b')); }
        check(!gate.frozen(), "RAII abandonment stranded freeze");
        auto invalid = image('b');
        invalid.state_sha256 = std::string(64, '4');
        rejected([&] { (void) gate.prepare(invalid); });
        check(!gate.frozen(), "incompatible image changed freeze");
    }
    std::cout << "HOST_GATE_ONLY PASS: 128 rounds; 8192 duplicate closes; 8192 blocked publications\n";
}
