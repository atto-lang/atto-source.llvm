#include "oreslang/runtime/NativeActorPubSub.hpp"
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

using namespace oreslang::runtime;
using Bus = NativeActorPubSubAdmission<std::string>;
using Other = NativeActorPubSubAdmission<std::uint8_t>;
using Policy = Bus::DeliveryPolicy;

static void check(bool ok, const char* why) {
    if (!ok) throw std::logic_error(why);
}

static void profile(Policy policy) {
    NativeActorMembershipRegistry registry(101, 4, 1);
    const auto group = registry.create_group(1, 4);
    for (std::uint64_t id = 1; id <= 4; ++id) {
        check(registry.register_actor(id, 1), "register");
        check(registry.join(group, id, 1), "join");
    }
    auto ledger = std::make_shared<NativeActorPubSubResourceLedger>(4, 4, 5);
    {
        Bus bus(registry, 1, 4, 3, 4, 2, 5, ledger);
        Other other(registry, 1, 4, 3, 4, 1, 5, ledger);
        const std::size_t event_capacity = policy == Policy::Latest ? 1 : 2;
        bus.define_topic(1, "events", policy, event_capacity);
        other.define_topic(1, "peer", Other::DeliveryPolicy::Reliable, 1);
        check(bus.subscribe(1, "events", 2, 1), "subscribe A");
        check(bus.subscribe(1, "events", 3, 1), "subscribe B");
        check(other.subscribe(1, "peer", 4, 1), "subscribe peer");
        check(other.publish(1, "peer", 1, 1, std::uint8_t{7}).accepted == 1, "peer charge");
        auto usage = [&](std::size_t bytes) {
            check(ledger->queued_payload_bytes() == bytes, "shared byte balance");
            check(ledger->allocated_queue_slots() == 2 * event_capacity + 1, "slot balance");
        };
        auto publish = [&](const std::string& v) {
            return bus.publish(1, "events", 1, 1, v);
        };
        auto read = [&](std::uint64_t id) {
            return bus.try_read(1, "events", id, 1);
        };
        auto release_peer = [&] {
            check(other.try_read(1, "peer", 4, 1).value() == 7, "peer FIFO");
        };
        usage(1);
        if (policy == Policy::Reliable) {
            auto r = publish("ab");
            check(r.backpressured && !r.sequence && !r.accepted, "reliable atomic rejection");
            usage(1);
            check(!read(2) && !read(3), "partial reliable delivery");
            r = publish("a");
            check(r.sequence == 1 && r.accepted == 2 && !r.dropped, "reliable initial publish");
            usage(3);
            r = publish("b");
            check(r.backpressured && !r.sequence && !r.accepted, "reliable aggregate denial");
            usage(3);
            check(read(2).value() == "a", "reliable A head");
            usage(2);
            r = publish("b");
            check(r.sequence == 2 && r.accepted == 2, "reliable retry");
            usage(4);
            check(read(2).value() == "b", "reliable A retry");
            check(read(3).value() == "a" && read(3).value() == "b", "reliable B FIFO");
            usage(1);
            release_peer();
            usage(0);
        } else if (policy == Policy::Latest) {
            auto r = publish("a");
            check(r.sequence == 1 && r.accepted == 2 && !r.coalesced, "latest initial");
            usage(3);
            bool denied = false;
            try { (void)publish("ab"); } catch (const std::logic_error&) { denied = true; }
            check(denied, "latest quota rejection");
            usage(3);
            check(read(2).value() == "a" && read(3).value() == "a", "latest rejection erased old data");
            usage(1);
            release_peer();
            r = publish("ab");
            check(r.sequence == 2 && r.accepted == 2 && !r.coalesced, "latest sequence after denial");
            usage(4);
            r = publish("x");
            check(r.sequence == 3 && r.accepted == 2 && r.coalesced == 2 && !r.dropped, "latest replacement");
            usage(2);
            using Status = Bus::ReadIntoStatus;
            check(bus.try_read_into(1, "events", 2, 1, [](const std::string& v) {
                check(v == "x", "latest read sink value");
                return false;
            }) == Status::InsufficientCapacity, "undersized sink outcome");
            usage(2);
            bool threw = false;
            try {
                (void)bus.try_read_into(1, "events", 2, 1, [](const std::string&) -> bool {
                    throw std::runtime_error("trusted sink failure");
                });
            } catch (const std::runtime_error&) { threw = true; }
            check(threw, "sink exception propagated");
            usage(2);
            check(read(2).value() == "x" && read(3).value() == "x", "latest retained values");
            usage(0);
        } else {
            auto r = publish("ab");
            check(r.sequence == 1 && r.subscribers == 2 && r.accepted == 1 && r.dropped == 1, "lossy partial");
            usage(3);
            r = publish("ab");
            check(r.sequence == 2 && !r.accepted && r.dropped == 2, "lossy all-drop sequence");
            usage(3);
            const auto a = read(2), b = read(3);
            check(a.has_value() != b.has_value(), "lossy receipt mismatched queues");
            check((a ? *a : *b) == "ab", "lossy value");
            usage(1);
            release_peer();
            r = publish("ab");
            check(r.sequence == 3 && r.accepted == 2 && !r.dropped, "lossy capacity recovered");
            usage(4);
            check(read(2).value() == "ab" && read(3).value() == "ab", "lossy recovered FIFO");
            usage(0);
        }
        check(bus.unsubscribe(1, "events", 2, 1), "unsubscribe A");
        check(bus.unsubscribe(1, "events", 3, 1), "unsubscribe B");
        const auto empty = publish("a");
        check(empty.sequence != 0 && !empty.subscribers && !empty.accepted && !empty.dropped, "zero recipient publish");
        check(ledger->queued_payload_bytes() == 0 && ledger->allocated_queue_slots() == 1, "zero recipient debt");
    }
    check(ledger->queued_payload_bytes() == 0 && ledger->allocated_queue_slots() == 0, "destructor debt");
}

int main() {
    profile(Policy::Reliable);
    profile(Policy::Latest);
    profile(Policy::Lossy);
    std::cout << "PUBSUB_POLICY_BUDGET_PASS profiles=3 cross_type_budget=3\n";
}
