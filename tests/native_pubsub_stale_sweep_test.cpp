#include "oreslang/runtime/NativeActorPubSub.hpp"
#include <iostream>
#include <stdexcept>
#include <string>
using namespace oreslang::runtime;
static void check(bool x) { if (!x) throw std::logic_error("sweep invariant"); }
int main() {
    NativeActorMembershipRegistry m(901, 4, 4);
    using Bus = NativeActorPubSubAdmission<std::string>;
    auto ledger = std::make_shared<NativeActorPubSubResourceLedger>(1, 16, 1);
    Bus bus(m,1,1,16,16,1,1,ledger);
    check(m.register_actor(1,1) && m.register_actor(2,1));
    for(int i=0;i<128;++i) {
        auto g=m.create_group(1,4);
        check(m.join(g,1,1) && m.join(g,2,1));
        bus.define_topic(1,"sweep",Bus::DeliveryPolicy::Reliable,1);
        check(bus.subscribe(1,"sweep",2,1));
        check(bus.publish(1,"sweep",1,1,"abc").accepted==1);
        auto live=bus.sweep_stale();
        check(live.topics==0 && live.subscriptions==0);
        check(ledger->queued_payload_bytes()==3 && ledger->allocated_queue_slots()==1);
        check(m.leave(1,2,1));
        auto left=bus.sweep_stale();
        check(left.topics==0 && left.subscriptions==1);
        check(ledger->queued_payload_bytes()==0 && ledger->allocated_queue_slots()==0);
        check(m.join(g,2,1) && bus.subscribe(1,"sweep",2,1));
        check(bus.publish(1,"sweep",1,1,"def").accepted==1);
        check(m.close_group(1));
        auto closed=bus.sweep_stale();
        check(closed.topics==1 && closed.subscriptions==1);
        check(ledger->queued_payload_bytes()==0 && ledger->allocated_queue_slots()==0);
        auto duplicate=bus.sweep_stale();
        check(duplicate.topics==0 && duplicate.subscriptions==0);
    }
    std::cout << "STALE_SWEEP_PASS cycles=128 live_preserved=128 leave_reclaims=128 close_reclaims=128 duplicate_noops=128\n";
}
