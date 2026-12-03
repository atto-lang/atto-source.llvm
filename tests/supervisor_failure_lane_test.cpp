#include "oreslang/runtime/SupervisorFailureLane.hpp"

#include <stdexcept>
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("check failed: " #condition); } while (false)
#include <deque>
#include <stdexcept>
#include <string>
#include <vector>

using Lane = oreslang::SupervisorFailureLane;

namespace {
Lane::ActorKey key(int id, std::uint64_t generation = 1) {
    return {"child-" + std::to_string(id), generation};
}

struct Recorder final : Lane::Handler {
    std::vector<Lane::Kind> events;
    std::vector<Lane::Kind> origins;
    std::vector<std::uint32_t> origin_codes;
    bool fail_once = false;
    void add(const Lane::Failure& event) {
        if (fail_once) { fail_once = false; throw std::runtime_error("retry"); }
        events.push_back(event.kind);
        origins.push_back(event.origin_kind);
        origin_codes.push_back(event.origin_code);
    }
    void on_throw(const Lane::Failure& event) override { add(event); }
    void on_raise(const Lane::Failure& event) override { add(event); }
    void on_panic(const Lane::Failure& event) override { add(event); }
    void on_cancel(const Lane::Failure& event) override { add(event); }
    void on_host_failure(const Lane::Failure& event) override { add(event); }
};
}

int main() {
    Lane lane(5);
    std::deque<int> normal_mail;
    for (int i = 0; i < 100000; ++i) normal_mail.push_back(i);

    const Lane::Kind kinds[] = {
        Lane::Kind::Throw, Lane::Kind::Raise, Lane::Kind::Panic,
        Lane::Kind::Cancel, Lane::Kind::HostFailure
    };
    for (int i = 0; i < 5; ++i) {
        lane.reserve(key(i));
        CHECK(lane.publish({key(i), kinds[i], std::string(1000, 'x')}));
        CHECK(!lane.publish({key(i), kinds[i], "duplicate"}));
    }
    CHECK(lane.pending_count() == 5);
    bool full = false;
    try { lane.reserve(key(99)); }
    catch (const std::logic_error&) { full = true; }
    CHECK(full);

    Recorder handler;
    handler.fail_once = true;
    bool caught = false;
    try { lane.dispatch_one(handler); }
    catch (const std::runtime_error&) { caught = true; }
    CHECK(caught);
    CHECK(lane.pending_count() == 5);
    // Failure was requeued behind the remaining CONTROL events.
    for (int i = 1; i < 5; ++i) CHECK(lane.dispatch_one(handler));
    CHECK(lane.dispatch_one(handler));
    CHECK(!lane.dispatch_one(handler));
    CHECK(lane.reserved_count() == 0);
    CHECK(handler.events.size() == 5);
    CHECK(handler.events[0] == Lane::Kind::Panic);
    CHECK(handler.events[1] == Lane::Kind::Panic);
    CHECK(handler.events[4] == Lane::Kind::Panic);
    CHECK(handler.origins == std::vector<Lane::Kind>({
        Lane::Kind::Raise, Lane::Kind::Panic, Lane::Kind::Cancel,
        Lane::Kind::HostFailure, Lane::Kind::Throw
    }));
    CHECK(handler.origin_codes == std::vector<std::uint32_t>(5, 0u));
    CHECK(normal_mail.size() == 100000);

    lane.reserve(key(1, 2));
    caught = false;
    try { lane.publish({key(1, 1), Lane::Kind::Panic, "stale"}); }
    catch (const std::logic_error&) { caught = true; }
    CHECK(caught);
    lane.publish({key(1, 2), Lane::Kind::Panic, std::string(1000, 'z')});
    CHECK(lane.poll()->summary.size() == 512);
    lane.retry(key(1, 2));
    CHECK(lane.dispatch_one(handler));
    CHECK(lane.reserved_count() == 0);

    // Native low-allocation panic path uses storage reserved at spawn.
    Lane preallocated(2);
    preallocated.reserve(key(77));
    const std::string oversized(2000, 'p');
    CHECK(preallocated.publish_preallocated(
        key(77), Lane::Kind::Panic, oversized, "daddy-root"));
    CHECK(!preallocated.publish_preallocated(
        key(77), Lane::Kind::Raise, "duplicate"));
    const auto terminal = preallocated.poll();
    CHECK(terminal.has_value());
    CHECK(terminal->summary.size() == 512);
    CHECK(terminal->parent_id == "daddy-root");
    CHECK(terminal->kind == Lane::Kind::Panic);
    CHECK(terminal->origin_kind == Lane::Kind::Panic);
    preallocated.ack(key(77));
    CHECK(preallocated.reserved_count() == 0);

    // Reservation may be reused, but the previous generation is rejected.
    preallocated.reserve(key(77, 2));
    bool stale = false;
    try {
        preallocated.publish_preallocated(
            key(77), Lane::Kind::Panic, "old generation");
    } catch (const std::logic_error&) { stale = true; }
    CHECK(stale);
    preallocated.retire_gracefully(key(77, 2));
    CHECK(preallocated.reserved_count() == 0);

    // Same 512-byte scalar-safe CONTROL envelope as the Java supervisor.
    const std::string rocket = "\xf0\x9f\x9a\xa8";
    Lane unicode_lane(4);
    unicode_lane.reserve(key(88));
    CHECK(unicode_lane.publish_preallocated(
        key(88), Lane::Kind::Panic, std::string(130, 'x') + rocket));
    CHECK(unicode_lane.poll()->summary == std::string(130, 'x') + rocket);
    unicode_lane.ack(key(88));

    unicode_lane.reserve(key(89));
    CHECK(unicode_lane.publish_preallocated(
        key(89), Lane::Kind::Panic, std::string(510, 'x') + rocket));
    CHECK(unicode_lane.poll()->summary == std::string(510, 'x'));
    unicode_lane.ack(key(89));

    unicode_lane.reserve(key(90));
    const auto malformed = std::string("\xed\xa0\x80", 3) + rocket;
    CHECK(unicode_lane.publish_preallocated(
        key(90), Lane::Kind::Panic, malformed, std::string(127, 'p') + rocket));
    const auto event = unicode_lane.poll();
    CHECK(event.has_value());
    CHECK(event->summary == "???" + rocket);
    CHECK(event->parent_id == std::string(127, 'p'));
    unicode_lane.ack(key(90));

    unicode_lane.reserve(key(91));
    bool rejected = false;
    try {
        unicode_lane.publish_preallocated(
            key(91), static_cast<Lane::Kind>(99), "forged");
    } catch (const std::invalid_argument&) { rejected = true; }
    CHECK(rejected);
    CHECK(unicode_lane.pending_count() == 0);
    CHECK(unicode_lane.publish_preallocated(key(91), Lane::Kind::Panic, "valid"));
    unicode_lane.ack(unicode_lane.poll()->actor);

    // Direct low-level lane writers must normalize unhandled actor
    // Throw/Raise to supervisor-visible Panic and retain provenance.
    Lane normalized(2);
    normalized.reserve(key(101));
    normalized.reserve(key(102));
    CHECK(normalized.publish_preallocated(key(101), Lane::Kind::Throw,
            "first", "parent", std::nullopt, 0xffffffffu));
    CHECK(normalized.publish_preallocated(key(102), Lane::Kind::Raise,
            "second", "parent", std::nullopt, 91u));
    auto thrown = normalized.poll();
    CHECK(thrown && thrown->kind == Lane::Kind::Panic);
    CHECK(thrown->origin_kind == Lane::Kind::Throw);
    CHECK(thrown->origin_code == 0xffffffffu);
    normalized.ack(key(101));
    auto raised = normalized.poll();
    CHECK(raised && raised->kind == Lane::Kind::Panic);
    CHECK(raised->origin_kind == Lane::Kind::Raise);
    CHECK(raised->origin_code == 91u);
    normalized.ack(key(102));

    normalized.reserve(key(103));
    bool mismatched = false;
    try {
        normalized.publish_preallocated(
            key(103), Lane::Kind::Throw, "bad", "parent", Lane::Kind::Raise);
    } catch (const std::invalid_argument&) { mismatched = true; }
    CHECK(mismatched && normalized.pending_count() == 0);
    normalized.retire_gracefully(key(103));
    // Attempt-specific settlement: stale retries/ACKs cannot erase a new offer,
    // foreign lane receipts cannot settle, and key-only legacy APIs fail closed.
    Lane strict(2), other(1);
    const auto id = key(200);
    strict.reserve(id); other.reserve(id);
    CHECK(strict.publish_preallocated(id, Lane::Kind::Panic, "first"));
    CHECK(other.publish_preallocated(id, Lane::Kind::Panic, "other"));
    auto first = strict.poll_attempt();
    auto foreign = other.poll_attempt();
    CHECK(first && foreign && first->notice().summary == "first");
    const auto rejects = [](auto fn) {
        bool rejected = false;
        try { fn(); } catch (const std::logic_error&) { rejected = true; }
        CHECK(rejected);
    };
    rejects([&]{ strict.ack(id); });
    rejects([&]{ strict.retry(id); });
    rejects([&]{ strict.ack(*foreign); });
    strict.retry(*first);
    rejects([&]{ (void)strict.poll(); });
    CHECK(strict.pending_count() == 1 && strict.reserved_count() == 1);
    auto second = strict.poll_attempt();
    CHECK(second && second->notice().summary == "first");
    rejects([&]{ strict.ack(*first); });
    rejects([&]{ strict.retry(*first); });
    CHECK(strict.reserved_count() == 1 && strict.pending_count() == 0);
    strict.ack(*second);
    rejects([&]{ strict.ack(*second); });
    CHECK(strict.reserved_count() == 0);
    // Even re-reserving the same host key cannot revive an old receipt.
    strict.reserve(id);
    CHECK(strict.publish_preallocated(id, Lane::Kind::Panic, "replacement"));
    auto third = strict.poll_attempt();
    CHECK(third);
    rejects([&]{ strict.ack(*second); });
    strict.ack(*third);
    other.ack(*foreign);
    CHECK(strict.reserved_count() == 0 && other.reserved_count() == 0);
    // Retain all old identities. No finite numeric sequence, pointer ABA,
    // same-key replacement or moved-from token may grant stale settlement.
    Lane identity_lane(1);
    const auto reused = key(201);
    identity_lane.reserve(reused);
    CHECK(identity_lane.publish_preallocated(reused, Lane::Kind::Panic, "retained"));
    std::vector<Lane::Delivery> retired;
    retired.reserve(1024);
    for (int i = 0; i < 1024; ++i) {
        auto current = identity_lane.poll_attempt();
        CHECK(current && current->notice().summary == "retained");
        for (const auto& old : retired) CHECK(!old.same_attempt(*current));
        if (!retired.empty()) {
            rejects([&]{ identity_lane.ack(retired.back()); });
            rejects([&]{ identity_lane.retry(retired.back()); });
        }
        auto copy = *current;
        CHECK(copy.same_attempt(*current));
        identity_lane.retry(copy);
        retired.push_back(std::move(*current));
        CHECK(identity_lane.pending_count() == 1 && identity_lane.reserved_count() == 1);
    }
    auto final_offer = identity_lane.poll_attempt();
    CHECK(final_offer);
    auto moved = std::move(*final_offer);
    CHECK(!final_offer->same_attempt(moved));
    rejects([&]{ identity_lane.ack(*final_offer); });
    rejects([&]{ identity_lane.retry(*final_offer); });
    identity_lane.ack(moved);
    identity_lane.reserve(reused);
    CHECK(identity_lane.publish_preallocated(reused, Lane::Kind::Panic, "retained"));
    auto replacement = identity_lane.poll_attempt();
    CHECK(replacement);
    for (const auto& old : retired) {
        CHECK(!old.same_attempt(*replacement));
        rejects([&]{ identity_lane.ack(old); });
        rejects([&]{ identity_lane.retry(old); });
    }
    rejects([&]{ identity_lane.ack(moved); });
    CHECK(identity_lane.reserved_count() == 1 && identity_lane.pending_count() == 0);
    identity_lane.ack(*replacement);
    CHECK(identity_lane.reserved_count() == 0);

    // An old lane token must not become authoritative when its owning lane
    // is destroyed and a new lane offers an identical actor key.
    const auto dead_receipt = [&] {
        Lane temporary(1);
        temporary.reserve(reused);
        CHECK(temporary.publish_preallocated(reused, Lane::Kind::Panic, "same"));
        return *temporary.poll_attempt();
    }();
    Lane successor(1);
    successor.reserve(reused);
    CHECK(successor.publish_preallocated(reused, Lane::Kind::Panic, "same"));
    auto successor_receipt = successor.poll_attempt();
    CHECK(successor_receipt && !dead_receipt.same_attempt(*successor_receipt));
    rejects([&]{ successor.ack(dead_receipt); });
    rejects([&]{ successor.retry(dead_receipt); });
    successor.ack(*successor_receipt);
    CHECK(successor.reserved_count() == 0);
    return 0;
}
