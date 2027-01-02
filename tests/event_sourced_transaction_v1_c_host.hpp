// What event_sourced_transaction_v1_host.cpp uses of the C++ classes, through the C interface.
#pragma once
#define ATTO_EVENT_SOURCED_PROBE probe_
#include "EventSourcedTransactionV1.hpp"
static atto::event_sourced_v1::Probe probe_;
#include "EventSourcedHostV1.cpp"

namespace c_host {
inline Input in(const std::string& of) { return {reinterpret_cast<const std::uint8_t*>(of.data()), static_cast<std::int64_t>(of.size())}; }
inline Input in(const Bytes& of) { return {of.data(), static_cast<std::int64_t>(of.size())}; }

struct Store {
    Store(const std::string& file, const std::string& tenant) {
        char error[64];
        handle = atto_event_sourced_store_open_v1(in(file), in(tenant), error);
        if (!handle) fail(error);
    }
    ~Store() { atto_event_sourced_store_close_v1(handle); }
    atto_event_sourced_store_v1* handle;
};

class Actor {
public:
    struct State {
        std::int64_t number;
        Bytes bytes;
        std::int64_t version() const { return number; }
        const Bytes& state() const { return bytes; }
    };
    Actor(Store& store, const Program& program, const std::string& key, Probe probe = {}) {
        if (probe) probe_ = std::move(probe);
        char error[64];
        handle = atto_event_sourced_actor_new_v1(store.handle, &program, in(key), error);
        if (!handle) fail(error);
        const Reply opened = finish(atto_event_sourced_open_v1(handle));
        if (opened.status != Status::Committed) fail(opened.detail);
    }
    ~Actor() { atto_event_sourced_actor_free_v1(handle); }
    State machine() const {
        atto_event_sourced_state_v1 now;
        atto_event_sourced_state_of_v1(handle, &now);
        return {now.version, bytes(now.state)};
    }
    Reply submit(const std::string& operation, const Bytes& command) { return finish(atto_event_sourced_submit_v1(handle, in(operation), in(command))); }
    void save() { finish(atto_event_sourced_save_v1(handle)); }
    Reply reply() const {
        atto_event_sourced_reply_v1_t said;
        atto_event_sourced_reply_v1(handle, &said);
        return {static_cast<Status>(said.status), said.version, said.duplicate != 0, {}, text(said.detail)};
    }
    std::vector<Effect> take_effects() {
        std::vector<Effect> out;
        for (atto_event_sourced_effect_v1 effect; atto_event_sourced_take_effect_v1(handle, &effect);) {
            Effect one;
            one.operation = text(effect.operation);
            one.position = effect.position;
            one.value = bytes(effect.value);
            out.push_back(std::move(one));
        }
        return out;
    }
    atto_event_sourced_actor_v1* handle;

private:
    Reply finish(std::int32_t more) {
        for (; more; more = atto_event_sourced_next_v1(handle)) atto_event_sourced_work_v1(handle);
        return reply();
    }
};

struct Transaction {
    struct Command {
        Actor* actor;
        Bytes command;
    };
    static TransactionReply commit(const std::string& operation, const std::vector<Command>& commands) {
        std::vector<atto_event_sourced_actor_v1*> actors;
        std::vector<Input> encoded;
        for (const Command& one : commands) {
            actors.push_back(one.actor->handle);
            encoded.push_back(in(one.command));
        }
        auto* all = atto_event_sourced_transaction_new_v1(actors.data(), static_cast<std::int64_t>(actors.size()));
        for (auto more = atto_event_sourced_transaction_commit_v1(all, in(operation), encoded.data()); more; more = atto_event_sourced_transaction_next_v1(all))
            atto_event_sourced_transaction_work_v1(all);
        atto_event_sourced_transaction_reply_v1_t said;
        atto_event_sourced_transaction_reply_v1(all, &said);
        TransactionReply out{static_cast<Status>(said.status), {}, text(said.detail), {}};
        if (said.part >= 0) out.part = static_cast<std::size_t>(said.part);
        if (said.stored) for (const Command& one : commands) out.replies.push_back(one.actor->reply());
        atto_event_sourced_transaction_free_v1(all);
        return out;
    }
};
}  // namespace c_host
