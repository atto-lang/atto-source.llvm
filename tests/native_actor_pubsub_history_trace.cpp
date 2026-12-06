// Host runtime trace fixture. Records public API outcomes, never guesses sequence.
#include "oreslang/runtime/NativeActorPubSub.hpp"
#include <atomic>
#include <exception>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
using Bus = oreslang::runtime::NativeActorPubSubAdmission<std::string>;
using Registry = oreslang::runtime::NativeActorMembershipRegistry;

static std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (unsigned char ch : s) {
        if (ch < 32 || ch > 126) throw std::runtime_error("unexpected non-ASCII test payload");
        if (ch == '"' || ch == '\\') out += '\\';
        out += static_cast<char>(ch);
    }
    return out + "\"";
}
static std::string operation(const char* id, unsigned start, unsigned end,
                             const char* kind, const std::string& arg,
                             const std::string& result) {
    std::ostringstream out;
    out << "{\"id\":" << quoted(id) << ",\"start\":" << start
        << ",\"end\":" << end << ",\"kind\":" << quoted(kind)
        << ",\"arg\":" << arg << ",\"result\":" << result << "}";
    return out.str();
}
static void trial(unsigned trial_id) {
    Registry members(100 + trial_id, 2, 2);
    const auto group = members.create_group(1, 4);
    for (std::uint64_t id = 10; id != 14; ++id) {
        if (!members.register_actor(id, 1) || !members.join(group, id, 1))
            throw std::runtime_error("setup failed");
    }
    Bus bus(members, 2, 2);
    bus.define_topic(1, "history", Bus::DeliveryPolicy::Reliable, 1);
    if (!bus.subscribe(1, "history", 12, 1) || !bus.subscribe(1, "history", 13, 1))
        throw std::runtime_error("subscribe failed");
    std::atomic<unsigned> clock{0}, ready{0};
    std::vector<std::string> rows(10);
    const auto stamp = [&] { return clock.fetch_add(1, std::memory_order_seq_cst); };
    const auto publish = [&](unsigned slot, const char* id, std::uint64_t actor,
                             const char* value, bool overlap) {
        const unsigned start = stamp();
        if (overlap) {
            ready.fetch_add(1, std::memory_order_seq_cst);
            while (ready.load(std::memory_order_seq_cst) != 2) std::this_thread::yield();
        }
        const auto r = bus.publish(1, "history", actor, 1, value);
        const unsigned end = stamp();
        std::ostringstream result;
        result << "{\"subscribers\":" << r.subscribers << ",\"accepted\":" << r.accepted
               << ",\"dropped\":" << r.dropped << ",\"coalesced\":" << r.coalesced
               << ",\"backpressured\":" << (r.backpressured ? "true" : "false")
               << ",\"sequence\":" << r.sequence << "}";
        rows[slot] = operation(id, start, end, "publish",
                              "{\"value\":" + quoted(value) + "}", result.str());
    };
    const auto read = [&](unsigned slot, const char* id, const char* subscriber,
                          std::uint64_t actor) {
        const unsigned start = stamp();
        const auto value = bus.try_read(1, "history", actor, 1);
        const unsigned end = stamp();
        rows[slot] = operation(id, start, end, "read",
            "{\"subscriber\":" + quoted(subscriber) + "}",
            std::string("{\"present\":") + (value ? "true" : "false")
                + ",\"value\":" + quoted(value.value_or("")) + "}");
    };
    std::exception_ptr e1, e2;
    // Both start stamps precede either response, without claiming the calls
    // actually execute simultaneously within the admission lock.
    std::thread a([&] { try { publish(0, "p", 10, "alpha", true); } catch (...) { e1 = std::current_exception(); } });
    // If thread construction fails, release and join the first thread.
    std::thread b;
    try {
        b = std::thread([&] { try { publish(1, "q", 11, "beta", true); } catch (...) { e2 = std::current_exception(); } });
    } catch (...) {
        ready.fetch_add(1, std::memory_order_seq_cst);
        a.join();
        throw;
    }
    a.join(); b.join();
    if (e1) std::rethrow_exception(e1);
    if (e2) std::rethrow_exception(e2);
    read(2, "ra", "a", 12);
    publish(3, "blocked", 10, "blocked", false);
    read(4, "rb", "b", 13);
    publish(5, "next", 11, "next", false);
    read(6, "ra2", "a", 12);
    read(7, "rb2", "b", 13);
    read(8, "empty_a", "a", 12);
    read(9, "empty_b", "b", 13);
    if (bus.queued_payload_bytes() != 0) throw std::runtime_error("leaked queue bytes");
    std::cout << "{\"profile\":\"native-reliable-fixed-membership-v1\","
                 "\"capacity\":1,\"subscribers\":[\"a\",\"b\"],\"operations\":[";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (i) std::cout << ',';
        std::cout << rows[i];
    }
    std::cout << "]}\n";
}
int main() {
    for (unsigned i = 0; i != 32; ++i) trial(i);
}
