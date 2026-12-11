#include "oreslang/runtime/NativeActorPubSub.hpp"
#include <iostream>
#include <stdexcept>
#include <string>
using namespace oreslang::runtime;
static void check(bool ok) { if (!ok) throw std::logic_error("registry binding invariant"); }
int main() {
    using Bus=NativeActorPubSubAdmission<std::string>;
    for(int i=0;i<128;++i) {
        auto ledger=std::make_shared<NativeActorPubSubResourceLedger>(2,8,2);
        {
            NativeActorMembershipRegistry a(5,2,2), b(5,2,2);
            check(a.registry_incarnation()!=b.registry_incarnation());
            Bus first(a,1,2,8,8,1,2,ledger);
            Bus same(a,1,2,8,8,1,2,ledger);
            bool refused=false;
            try { Bus foreign(b,1,2,8,8,1,2,ledger); }
            catch(const std::logic_error&) { refused=true; }
            check(refused);
            check(ledger->allocated_queue_slots()==0 && ledger->queued_payload_bytes()==0);
            auto g=a.create_group(1,2);
            check(a.register_actor(1,1) && a.join(g,1,1));
            first.define_topic(1,"x",Bus::DeliveryPolicy::Reliable,1);
            check(first.subscribe(1,"x",1,1));
            check(first.publish(1,"x",1,1,"abc").accepted==1);
            refused=false;
            try { Bus foreign(b,1,2,8,8,1,2,ledger); }
            catch(const std::logic_error&) { refused=true; }
            check(refused && ledger->allocated_queue_slots()==1 && ledger->queued_payload_bytes()==3);
        }
        check(ledger->allocated_queue_slots()==0 && ledger->queued_payload_bytes()==0);
        NativeActorMembershipRegistry replacement(5,2,2);
        bool refused=false;
        try { Bus foreign(replacement,1,2,8,8,1,2,ledger); }
        catch(const std::logic_error&) { refused=true; }
        check(refused);
    }
    std::cout << "REGISTRY_INTEGRATION_PASS cycles=128 foreign_refusals=384\n";
}
