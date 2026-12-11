#include "oreslang/runtime/NativeActorPubSub.hpp"
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
using namespace oreslang::runtime;
static void check(bool x) { if (!x) throw std::logic_error("sweep invariant"); }

// Same actor generation in different groups and buses, one shared ledger.
// Owner A teardown must not consume owner B's credit or buffered payload.
static void shared_owner_isolation() {
    using Bus = NativeActorPubSubAdmission<std::string>;
    NativeActorMembershipRegistry m(902, 4, 4);
    check(m.register_actor(1,1) && m.register_actor(2,1));
    for (int i=0; i<128; ++i) {
        auto a=m.create_group(1,4);
        auto b=m.create_group(2,4);
        check(m.join(a,1,1) && m.join(a,2,1));
        check(m.join(b,1,1) && m.join(b,2,1));
        auto ledger=std::make_shared<NativeActorPubSubResourceLedger>(2,6,2);
        Bus keep(m,1,2,6,6,1,2,ledger);
        keep.define_topic(2,"keep",Bus::DeliveryPolicy::Reliable,1);
        check(keep.subscribe(2,"keep",2,1));
        check(keep.publish(2,"keep",1,1,"new").accepted==1);
        {
            Bus stale(m,1,2,6,6,1,2,ledger);
            stale.define_topic(1,"stale",Bus::DeliveryPolicy::Reliable,1);
            check(stale.subscribe(1,"stale",2,1));
            check(stale.publish(1,"stale",1,1,"old").accepted==1);
            check(ledger->queued_payload_bytes()==6 && ledger->allocated_queue_slots()==2);
            // A third owner must not exceed the common actor/slot budget.
            {
                Bus third(m,1,2,6,6,1,2,ledger);
                third.define_topic(2,"third",Bus::DeliveryPolicy::Reliable,1);
                bool refused=false;
                try { (void)third.subscribe(2,"third",2,1); }
                catch (const std::logic_error&) { refused=true; }
                check(refused);
                check(ledger->queued_payload_bytes()==6 && ledger->allocated_queue_slots()==2);
                check(m.close_group(1));
                Bus::SweepReceipt dead{}, live{};
                std::thread t1([&]{ dead=stale.sweep_stale(); });
                std::thread t2([&]{ live=keep.sweep_stale(); });
                t1.join(); t2.join();
                check(dead.topics==1 && dead.subscriptions==1);
                check(live.topics==0 && live.subscriptions==0);
                check(ledger->queued_payload_bytes()==3 && ledger->allocated_queue_slots()==1);
                check(third.subscribe(2,"third",2,1));
                check(third.publish(2,"third",1,1,"aux").accepted==1);
                check(ledger->queued_payload_bytes()==6 && ledger->allocated_queue_slots()==2);
            }
            check(ledger->queued_payload_bytes()==3 && ledger->allocated_queue_slots()==1);
            auto replacement=m.create_group(1,4);
            check(m.join(replacement,1,1) && m.join(replacement,2,1));
            stale.define_topic(1,"stale",Bus::DeliveryPolicy::Reliable,1);
            check(stale.subscribe(1,"stale",2,1));
            check(stale.publish(1,"stale",1,1,"rep").accepted==1);
            check(ledger->queued_payload_bytes()==6 && ledger->allocated_queue_slots()==2);
            check(stale.sweep_stale().subscriptions==0);
        }
        check(ledger->queued_payload_bytes()==3 && ledger->allocated_queue_slots()==1);
        check(keep.try_read(2,"keep",2,1).value()=="new");
        check(ledger->queued_payload_bytes()==0 && ledger->allocated_queue_slots()==1);
        check(m.close_group(1) && m.close_group(2));
        check(keep.sweep_stale().subscriptions==1);
        check(ledger->allocated_queue_slots()==0);
    }
    std::cout << "SHARED_OWNER_PASS cycles=128 competing_sweeps=128 quota_refusals=128 owner_drops=256\n";
}

int main() {
    shared_owner_isolation();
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
