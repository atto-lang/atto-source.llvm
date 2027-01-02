#include "EventSourcedHostV1.h"
#include "EventSourcedTransactionV1.hpp"

#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>

#ifdef ATTO_EVENT_SOURCED_NODES
#include ATTO_EVENT_SOURCED_NODES
#endif

// Tests set a probe here.
#ifndef ATTO_EVENT_SOURCED_PROBE
#define ATTO_EVENT_SOURCED_PROBE {}
#endif

using namespace atto::event_sourced_v1;
using Input = atto_event_sourced_bytes_v1;

struct atto_event_sourced_store_v1 {
    std::unique_ptr<Storage> storage;
    /// A store does one thing at a time.
    std::mutex lock;
};
struct atto_event_sourced_actor_v1 {
    atto_event_sourced_actor_v1(atto_event_sourced_store_v1& from, const Program& program, const std::string& key)
        : store(from), machine(program, from.storage->tenant(), key) {}

    atto_event_sourced_store_v1& store;
    Machine machine;
    /// The work of this operation, and what storage said about it once it is done.
    std::optional<Job> job;
    std::optional<Outcome> outcome;
    bool opened = false, released = false;
    /// The one that waits for storage with this actor.
    atto_event_sourced_transaction_v1* transaction = nullptr;
    Reply reply{Status::Unavailable, 0, false, {}, "NOT_OPEN"};
    std::deque<Effect> effects;
    /// The one that the host looks at.
    Effect effect;
};
using Actor_ = atto_event_sourced_actor_v1;

struct atto_event_sourced_transaction_v1 {
    std::vector<Actor_*> actors;
    Transaction transaction;
    std::optional<Job> job;
    std::optional<Outcome> outcome;
    TransactionReply reply{Status::Unavailable, {}, "NOT_STARTED", {}};
    bool stored = false;

    void attach(atto_event_sourced_transaction_v1* to) { for (Actor_* actor : actors) actor->transaction = to; }
    /// The host broke it off. Nobody knows what storage did.
    void abandon() {
        if (!job) return;
        for (Actor_* actor : actors) actor->machine.stop(Status::OutcomeUnknown, "NOT_FINISHED");
        attach(nullptr);
        job.reset();
        outcome.reset();
        stored = false;
        reply = {Status::OutcomeUnknown, {}, "NOT_FINISHED", {}};
    }
};
using Transaction_ = atto_event_sourced_transaction_v1;

static std::string text(Input in) { return in.length > 0 ? std::string(reinterpret_cast<const char*>(in.data), static_cast<std::size_t>(in.length)) : std::string(); }
static Bytes bytes(Input in) { return in.length > 0 ? Bytes(in.data, in.data + in.length) : Bytes(); }
template <class T> static Input view(const T& of) {
    // Empty is not the same as nothing.
    return {of.empty() ? reinterpret_cast<const std::uint8_t*>("") : reinterpret_cast<const std::uint8_t*>(of.data()), static_cast<std::int64_t>(of.size())};
}
template <class T> static T* failed(char* error, const char* code, std::size_t room = 64) {
    std::snprintf(error, room, "%s", code);
    return nullptr;
}

static std::int32_t answer(Actor_& actor, Reply reply) {
    actor.job.reset();
    actor.outcome.reset();
    actor.reply = std::move(reply);
    for (Effect& effect : actor.machine.take_effects()) actor.effects.push_back(std::move(effect));
    return 0;
}
static std::int32_t start(Actor_& actor, std::optional<Job> job) {
    if (!job) return answer(actor, {Status::Committed, actor.machine.version(), false, {}, ""});
    actor.job = std::move(job);
    actor.outcome.reset();
    return 1;
}
static bool usable(Actor_& actor) {
    // The host broke off an operation. Nobody knows what storage did.
    if (actor.job) actor.machine.stop(Status::OutcomeUnknown, "NOT_FINISHED");
    if (actor.transaction) actor.transaction->abandon();
    if (!actor.opened || actor.released) answer(actor, {Status::Unavailable, 0, false, {}, actor.released ? "CLOSED" : "NOT_OPEN"});
    return actor.opened && !actor.released;
}
static std::int32_t start(Actor_& actor, std::variant<Reply, Job> step) {
    if (auto* reply = std::get_if<Reply>(&step)) return answer(actor, std::move(*reply));
    return start(actor, std::optional<Job>(std::get<Job>(std::move(step))));
}

atto_event_sourced_store_v1* atto_event_sourced_store_open_v1(Input path, Input tenant, char* error) try {
    auto out = std::make_unique<atto_event_sourced_store_v1>();
    out->storage = std::make_unique<Store>(text(path), text(tenant));
    return out.release();
} catch (const std::exception& e) { return failed<atto_event_sourced_store_v1>(error, e.what()); }

atto_event_sourced_store_v1* atto_event_sourced_store_open_nodes_v1(Input directory, char* error) try {
#ifdef ATTO_EVENT_SOURCED_NODES
    auto out = std::make_unique<atto_event_sourced_store_v1>();
    out->storage = std::make_unique<EventlogStorage>(text(directory));
    return out.release();
#else
    (void)directory;
    fail("NOT_BUILT_IN");
#endif
} catch (const std::exception& e) { return failed<atto_event_sourced_store_v1>(error, e.what(), 512); }

void atto_event_sourced_store_renew_v1(atto_event_sourced_store_v1* store) {
    std::lock_guard<std::mutex> guard(store->lock);
    try { store->storage->renew(); } catch (const Error&) {}  // The next operation says what is wrong.
}
void atto_event_sourced_store_close_v1(atto_event_sourced_store_v1* store) { delete store; }

Actor_* atto_event_sourced_actor_new_v1(atto_event_sourced_store_v1* store, const void* program, Input key, char* error) try {
    return new Actor_(*store, *static_cast<const Program*>(program), text(key));
} catch (const std::exception& e) { return failed<Actor_>(error, e.what()); }
void atto_event_sourced_actor_free_v1(Actor_* actor) {
    if (actor->transaction) actor->transaction->abandon();
    delete actor;
}

std::int32_t atto_event_sourced_open_v1(Actor_* actor) {
    if (actor->opened || actor->released) return answer(*actor, {Status::Unavailable, 0, false, {}, "ALREADY_OPEN"});
    return start(*actor, std::optional<Job>(actor->machine.open()));
}
std::int32_t atto_event_sourced_submit_v1(Actor_* actor, Input operation, Input command) {
    return usable(*actor) ? start(*actor, actor->machine.begin(text(operation), bytes(command))) : 0;
}
std::int32_t atto_event_sourced_confirm_v1(Actor_* actor, Input operation, std::int64_t position) {
    if (!usable(*actor)) return 0;
    Effect effect;
    effect.operation = text(operation);
    effect.position = position;
    return start(*actor, actor->machine.begin_confirm(effect));
}
std::int32_t atto_event_sourced_save_v1(Actor_* actor) { return usable(*actor) ? start(*actor, actor->machine.save()) : 0; }
std::int32_t atto_event_sourced_release_v1(Actor_* actor) {
    if (actor->released) return answer(*actor, {Status::Unavailable, 0, false, {}, "CLOSED"});
    if (actor->transaction) actor->transaction->abandon();
    actor->released = true;
    return start(*actor, actor->machine.release());
}

void atto_event_sourced_work_v1(Actor_* actor) {
    if (!actor->job || actor->outcome) return;
    std::lock_guard<std::mutex> guard(actor->store.lock);
    actor->outcome = perform(*actor->store.storage, *actor->job, ATTO_EVENT_SOURCED_PROBE);
}
std::int32_t atto_event_sourced_next_v1(Actor_* actor) {
    if (!actor->outcome) return actor->job ? 1 : 0;
    Machine& machine = actor->machine;
    const Job::Kind kind = actor->job->kind;
    Outcome outcome = std::move(*actor->outcome);
    actor->job.reset();
    switch (kind) {
        case Job::Kind::Append: case Job::Kind::Lookup: return answer(*actor, machine.finish(std::move(outcome)));
        case Job::Kind::Confirm: return answer(*actor, machine.finish_confirm(outcome));
        case Job::Kind::Save:
            machine.saved(outcome);
            return answer(*actor, {outcome.error.empty() ? Status::Committed : Status::Unavailable, machine.version(), false, {}, outcome.error});
        case Job::Kind::Release: return answer(*actor, {outcome.error.empty() ? Status::Committed : Status::Unavailable, 0, false, {}, outcome.error});
        default: break;
    }
    try {
        if (auto more = machine.recover(std::move(outcome))) return start(*actor, std::move(more));
    } catch (const Error& error) { return answer(*actor, {Status::Unavailable, 0, false, {}, error.what()}); }
    actor->opened = true;
    return answer(*actor, {Status::Committed, machine.version(), false, machine.state(), ""});
}

void atto_event_sourced_reply_v1(const Actor_* actor, atto_event_sourced_reply_v1_t* out) {
    const Reply& reply = actor->reply;
    *out = {static_cast<std::int32_t>(reply.status), reply.duplicate, reply.version, reply.state ? view(*reply.state) : Input{nullptr, 0}, view(reply.detail)};
}
void atto_event_sourced_state_of_v1(const Actor_* actor, atto_event_sourced_state_v1* out) {
    const Machine& now = actor->machine;
    *out = {now.version(), now.replayed(), now.epoch(), view(now.state())};
}
std::int32_t atto_event_sourced_take_effect_v1(Actor_* actor, atto_event_sourced_effect_v1* out) {
    if (actor->effects.empty()) return 0;
    actor->effect = std::move(actor->effects.front());
    actor->effects.pop_front();
    const Effect& effect = actor->effect;
    *out = {effect.position, view(effect.id), view(effect.operation), view(effect.type), view(effect.value)};
    return 1;
}

static std::int32_t answer(Transaction_& all, TransactionReply reply) {
    all.job.reset();
    all.outcome.reset();
    all.stored = !reply.replies.empty();
    for (std::size_t i = 0; i < reply.replies.size(); ++i) answer(*all.actors[i], std::move(reply.replies[i]));
    all.reply = std::move(reply);
    return 0;
}

Transaction_* atto_event_sourced_transaction_new_v1(Actor_* const* actors, std::int64_t count) {
    std::vector<Actor_*> list;
    std::vector<Machine*> machines;
    for (std::int64_t i = 0; i < count; ++i) {
        list.push_back(actors[i]);
        machines.push_back(&actors[i]->machine);
    }
    return new Transaction_{std::move(list), Transaction(std::move(machines)), {}, {}};
}
void atto_event_sourced_transaction_free_v1(Transaction_* all) {
    all->abandon();
    delete all;
}

std::int32_t atto_event_sourced_transaction_commit_v1(Transaction_* all, Input operation, const Input* commands) {
    all->abandon();
    std::vector<Bytes> encoded;
    for (std::size_t i = 0; i < all->actors.size(); ++i) {
        Actor_& actor = *all->actors[i];
        if (&actor.store != &all->actors[0]->store) return answer(*all, {Status::Fault, i, "DIFFERENT_STORES", {}});
        encoded.push_back(bytes(commands[i]));
    }
    for (std::size_t i = 0; i < all->actors.size(); ++i)
        if (!usable(*all->actors[i])) return answer(*all, {Status::Unavailable, i, all->actors[i]->reply.detail, {}});
    auto step = all->transaction.begin(text(operation), std::move(encoded));
    if (auto* reply = std::get_if<TransactionReply>(&step)) return answer(*all, std::move(*reply));
    all->job = std::get<Job>(std::move(step));
    all->attach(all);
    return 1;
}
void atto_event_sourced_transaction_work_v1(Transaction_* all) {
    if (!all->job || all->outcome) return;
    atto_event_sourced_store_v1& store = all->actors[0]->store;
    std::lock_guard<std::mutex> guard(store.lock);
    all->outcome = perform(*store.storage, *all->job, ATTO_EVENT_SOURCED_PROBE);
}
std::int32_t atto_event_sourced_transaction_next_v1(Transaction_* all) {
    if (!all->outcome) return all->job ? 1 : 0;
    all->attach(nullptr);
    return answer(*all, all->transaction.finish(std::move(*all->outcome)));
}
void atto_event_sourced_transaction_reply_v1(const Transaction_* all, atto_event_sourced_transaction_reply_v1_t* out) {
    const TransactionReply& reply = all->reply;
    *out = {static_cast<std::int32_t>(reply.status), all->stored, reply.part ? static_cast<std::int64_t>(*reply.part) : -1, view(reply.detail)};
}
