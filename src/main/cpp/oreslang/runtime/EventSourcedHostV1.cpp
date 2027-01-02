#include "EventSourcedHostV1.h"
#include "EventSourcedCallsV1.hpp"
#include "EventSourcedJournalsV1.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>

#ifdef ATTO_EVENT_SOURCED_NODES
#include ATTO_EVENT_SOURCED_NODES
#endif

// Tests set a probe here.
#ifndef ATTO_EVENT_SOURCED_PROBE
#define ATTO_EVENT_SOURCED_PROBE {}
#endif
// And a class that makes the steps between journals fail.
#ifndef ATTO_EVENT_SOURCED_FILE
#define ATTO_EVENT_SOURCED_FILE Store
#endif

using namespace atto::event_sourced_v1;
using Input = atto_event_sourced_bytes_v1;

static void watched(const char* when, const std::string& operation) {
    const Probe now = ATTO_EVENT_SOURCED_PROBE;
    if (now) now(when, operation);
}

struct atto_event_sourced_store_v1 {
    struct Journal {
        std::unique_ptr<Storage> storage;
        /// A journal does one thing at a time.
        std::mutex lock;
    };
    std::deque<Journal> journals;
    /// Only if there are several. The caller holds the locks of the journals that it uses.
    std::optional<Journals> several;

    explicit atto_event_sourced_store_v1(std::vector<std::unique_ptr<Storage>> all) {
        std::vector<Storage*> list;
        for (auto& one : all) {
            list.push_back(one.get());
            journals.emplace_back().storage = std::move(one);
        }
        if (list.size() > 1) several.emplace(std::move(list), watched, nullptr, [this](const Bytes& stream) { return epoch_of(stream); });
    }

    /// Always in the same order, so two callers never wait for each other.
    template <class Uses> std::vector<std::unique_lock<std::mutex>> hold(Uses uses) {
        std::vector<std::unique_lock<std::mutex>> out;
        for (std::size_t i = 0; i < journals.size(); ++i)
            if (uses(i)) out.emplace_back(journals[i].lock);
        return out;
    }
    std::vector<std::unique_lock<std::mutex>> hold() { return hold([](std::size_t) { return true; }); }

    /// The actors that have their owner here and can go on, also while they still read their
    /// events. If one of them has to cancel a transaction of somebody else, it keeps its owner.
    /// All others are taken for that, as from another program. The caller holds the lock of the
    /// actor's journal since it became the owner, so nobody can be in between.
    void opened(const Bytes& stream, std::int64_t epoch) {
        std::lock_guard<std::mutex> guard(epochs_lock_);
        if (several) epochs_[stream] = epoch;
    }
    void closed(const Bytes& stream, std::int64_t epoch) {
        std::lock_guard<std::mutex> guard(epochs_lock_);
        const auto found = epochs_.find(stream);
        // A newer owner of the same actor can also be here.
        if (found != epochs_.end() && found->second == epoch) epochs_.erase(found);
    }

private:
    std::int64_t epoch_of(const Bytes& stream) {
        std::lock_guard<std::mutex> guard(epochs_lock_);
        const auto found = epochs_.find(stream);
        return found == epochs_.end() ? 0 : found->second;
    }
    std::mutex epochs_lock_;
    std::map<Bytes, std::int64_t> epochs_;
};
struct atto_event_sourced_actor_v1 {
    atto_event_sourced_actor_v1(atto_event_sourced_store_v1& from, const Program& program, const std::string& key)
        : store(from), place(from.several ? from.several->place(program.space, program.actor_type, key) : 0),
          machine(program, from.journals[0].storage->tenant(), key) {}
    ~atto_event_sourced_actor_v1() { closed(); }
    void closed() { store.closed(machine.stream(), epoch); }
    /// The host broke something off. Nobody knows what storage did.
    void abandon() {
        machine.stop(Status::OutcomeUnknown, "NOT_FINISHED");
        closed();
    }

    atto_event_sourced_store_v1& store;
    /// Its journal.
    std::size_t place;
    Machine machine;
    /// Of the owner here. The machine gets it later.
    std::int64_t epoch = 0;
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
    /// Instead of a job and its outcome, if the actors are in several journals. These need
    /// many steps, and the actors decide between them. So `work` does all of it.
    struct Several {
        std::string operation;
        std::vector<Bytes> commands;
        std::optional<TransactionReply> reply;
    };
    std::optional<Several> several;
    TransactionReply reply{Status::Unavailable, {}, "NOT_STARTED", {}};
    bool stored = false;

    void attach(atto_event_sourced_transaction_v1* to) { for (Actor_* actor : actors) actor->transaction = to; }
    void abandon() {
        if (!job && !several) return;
        for (Actor_* actor : actors) actor->abandon();
        attach(nullptr);
        job.reset();
        several.reset();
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
    if (actor.job) actor.abandon();
    if (actor.transaction) actor.transaction->abandon();
    if (!actor.opened || actor.released) answer(actor, {Status::Unavailable, 0, false, {}, actor.released ? "CLOSED" : "NOT_OPEN"});
    return actor.opened && !actor.released;
}
static std::int32_t start(Actor_& actor, std::variant<Reply, Job> step) {
    if (auto* reply = std::get_if<Reply>(&step)) return answer(actor, std::move(*reply));
    return start(actor, std::optional<Job>(std::get<Job>(std::move(step))));
}

atto_event_sourced_store_v1* atto_event_sourced_store_open_v1(Input path, Input tenant, char* error) try {
    std::vector<std::unique_ptr<Storage>> one;
    one.push_back(std::make_unique<Store>(text(path), text(tenant)));
    return new atto_event_sourced_store_v1(std::move(one));
} catch (const std::exception& e) { return failed<atto_event_sourced_store_v1>(error, e.what()); }

template <class Open> static atto_event_sourced_store_v1* open_several(const Input* names, std::int64_t count, Open open) {
    if (count < 2) fail("INVALID_JOURNALS");
    std::vector<std::unique_ptr<Storage>> all;
    for (std::int64_t i = 0; i < count; ++i) {
        for (std::int64_t j = 0; j < i; ++j) if (text(names[i]) == text(names[j])) fail("SAME_JOURNAL_TWICE");
        all.push_back(open(text(names[i])));
        // The tenant is a part of the name of every actor.
        if (all.back()->tenant() != all[0]->tenant()) fail("DIFFERENT_TENANTS");
    }
    auto out = std::make_unique<atto_event_sourced_store_v1>(std::move(all));
    // Another program can do the same now, or was killed while it did. Atto programs wait as long.
    for (const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(12);;) {
        try {
            out->several->number();
            return out.release();
        } catch (const Error& error) {
            const std::string_view code = error.what();
            if ((code != "HELD" && code != "STALE_EPOCH") || std::chrono::steady_clock::now() > give_up) throw;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}
atto_event_sourced_store_v1* atto_event_sourced_store_open_several_v1(const Input* paths, std::int64_t count, Input tenant, char* error) try {
    return open_several(paths, count, [&](const std::string& path) { return std::make_unique<ATTO_EVENT_SOURCED_FILE>(path, text(tenant), true); });
} catch (const std::exception& e) { return failed<atto_event_sourced_store_v1>(error, e.what(), 512); }
std::int64_t atto_event_sourced_store_finish_open_v1(atto_event_sourced_store_v1* store) {
    if (!store->several) return 0;
    const auto locks = store->hold();
    return static_cast<std::int64_t>(store->several->finish_open());
}

atto_event_sourced_store_v1* atto_event_sourced_store_open_nodes_v1(Input directory, char* error) try {
#ifdef ATTO_EVENT_SOURCED_NODES
    std::vector<std::unique_ptr<Storage>> one;
    one.push_back(std::make_unique<EventlogStorage>(text(directory)));
    return new atto_event_sourced_store_v1(std::move(one));
#else
    (void)directory;
    fail("NOT_BUILT_IN");
#endif
} catch (const std::exception& e) { return failed<atto_event_sourced_store_v1>(error, e.what(), 512); }

atto_event_sourced_store_v1* atto_event_sourced_store_open_several_nodes_v1(const Input* directories, std::int64_t count, char* error) try {
#ifdef ATTO_EVENT_SOURCED_NODES
    return open_several(directories, count, [](const std::string& directory) { return std::make_unique<EventlogStorage>(directory); });
#else
    (void)directories;
    (void)count;
    fail("NOT_BUILT_IN");
#endif
} catch (const std::exception& e) { return failed<atto_event_sourced_store_v1>(error, e.what(), 512); }

void atto_event_sourced_store_renew_v1(atto_event_sourced_store_v1* store) {
    for (auto& one : store->journals) {
        std::lock_guard<std::mutex> guard(one.lock);
        try { one.storage->renew(); } catch (const Error&) {}  // The next operation says what is wrong.
    }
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
    actor->closed();
    return start(*actor, actor->machine.release());
}

/// Becomes the owner. If the actor waits for a transaction, that ends first.
static Outcome take(Actor_& actor) {
    atto_event_sourced_store_v1& store = actor.store;
    const Job& job = *actor.job;
    Storage& own = *store.journals[actor.place].storage;
    for (int tries = 0; tries < 4; ++tries) {
        // Most actors wait for nothing. So the first try needs only their own journal, and
        // another one that does not answer holds up nobody. After that, any can have the decision.
        const bool first = tries == 0;
        const auto locks = store.hold([&](std::size_t place) { return !first || place == actor.place; });
        Outcome out = perform(own, job);
        if (!out.error.empty()) return out;
        const std::int64_t epoch = out.taken.epoch;
        try {
            if (first ? !own.in_doubt(job.stream) : !store.several->settle(own, job.stream, epoch)) {
                store.opened(job.stream, actor.epoch = epoch);
                return out;
            }
        } catch (const Error& error) {
            // Another program was faster, and then the next question gets the answer.
            out.error = error.what();
        }
        // What it has read is old now.
        try { own.release(job.stream, epoch); } catch (const Error&) {}
        if (!out.error.empty() && out.error != "STALE_EPOCH" && out.error != "STREAM_RESERVED") return out;
    }
    Outcome out;
    out.error = "HELD";
    return out;
}
void atto_event_sourced_work_v1(Actor_* actor) {
    if (!actor->job || actor->outcome) return;
    if (actor->store.several && actor->job->kind == Job::Kind::Take) {
        actor->outcome = take(*actor);
        return;
    }
    auto& journal = actor->store.journals[actor->place];
    std::lock_guard<std::mutex> guard(journal.lock);
    actor->outcome = perform(*journal.storage, *actor->job, ATTO_EVENT_SOURCED_PROBE);
    if (actor->outcome->unknown) actor->closed();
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
    } catch (const Error& error) {
        actor->closed();
        return answer(*actor, {Status::Unavailable, 0, false, {}, error.what()});
    }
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
std::int32_t atto_event_sourced_stopped_v1(const Actor_* actor) { return actor->released || actor->machine.stopped(); }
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
    all.several.reset();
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
    return new Transaction_{std::move(list), Transaction(std::move(machines)), {}, {}, {}};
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
    for (const Actor_* actor : all->actors)
        if (actor->place != all->actors[0]->place) {
            all->several = Transaction_::Several{text(operation), std::move(encoded), {}};
            all->attach(all);
            return 1;
        }
    auto step = all->transaction.begin(text(operation), std::move(encoded));
    if (auto* reply = std::get_if<TransactionReply>(&step)) return answer(*all, std::move(*reply));
    all->job = std::get<Job>(std::move(step));
    all->attach(all);
    return 1;
}
void atto_event_sourced_transaction_work_v1(Transaction_* all) {
    if (all->several) {
        if (all->several->reply) return;
        atto_event_sourced_store_v1& store = all->actors[0]->store;
        std::vector<Journals::Command> commands;
        for (std::size_t i = 0; i < all->actors.size(); ++i)
            commands.push_back({&all->actors[i]->machine, store.journals[all->actors[i]->place].storage.get(), &all->several->commands[i]});
        const auto locks = store.hold([&](std::size_t place) {
            return std::any_of(all->actors.begin(), all->actors.end(), [&](const Actor_* actor) { return actor->place == place; });
        });
        all->several->reply = store.several->commit(all->several->operation, commands);
        for (Actor_* actor : all->actors) if (actor->machine.stopped()) actor->closed();
        return;
    }
    if (!all->job || all->outcome) return;
    auto& journal = all->actors[0]->store.journals[all->actors[0]->place];
    std::lock_guard<std::mutex> guard(journal.lock);
    all->outcome = perform(*journal.storage, *all->job, ATTO_EVENT_SOURCED_PROBE);
    if (all->outcome->unknown) for (Actor_* actor : all->actors) actor->closed();
}
std::int32_t atto_event_sourced_transaction_next_v1(Transaction_* all) {
    if (all->several) {
        if (!all->several->reply) return 1;
        all->attach(nullptr);
        return answer(*all, std::move(*all->several->reply));
    }
    if (!all->outcome) return all->job ? 1 : 0;
    all->attach(nullptr);
    return answer(*all, all->transaction.finish(std::move(*all->outcome)));
}
void atto_event_sourced_transaction_reply_v1(const Transaction_* all, atto_event_sourced_transaction_reply_v1_t* out) {
    const TransactionReply& reply = all->reply;
    *out = {static_cast<std::int32_t>(reply.status), all->stored, reply.part ? static_cast<std::int64_t>(*reply.part) : -1, view(reply.detail)};
}

struct atto_event_sourced_calls_v1 {
    atto_event_sourced_calls_v1(atto_event_sourced_store_v1& from, const void* const* programs, std::size_t count, std::size_t most_open)
        : store(from), calls(journals(from), list(programs, count).data(), count, most_open, watched) {}
    static std::vector<Storage*> journals(atto_event_sourced_store_v1& from) {
        std::vector<Storage*> out;
        for (auto& one : from.journals) out.push_back(one.storage.get());
        return out;
    }
    static std::vector<const Program*> list(const void* const* programs, std::size_t count) {
        std::vector<const Program*> out;
        for (std::size_t i = 0; i < count; ++i) out.push_back(static_cast<const Program*>(programs[i]));
        return out;
    }

    atto_event_sourced_store_v1& store;
    /// Uses the journals only while this holds all their locks. Renewing a lease waits for it.
    Calls calls;
    std::vector<std::string> answers;
};
using Calls_ = atto_event_sourced_calls_v1;

Calls_* atto_event_sourced_calls_new_v1(atto_event_sourced_store_v1* store, const void* const* programs, std::int64_t count, std::int64_t most_open, char* error) try {
    if (count < 1 || most_open < 1) fail("INVALID_CALLS");
    return new Calls_(*store, programs, static_cast<std::size_t>(count), static_cast<std::size_t>(most_open));
} catch (const std::exception& e) { return failed<Calls_>(error, e.what()); }
void atto_event_sourced_calls_free_v1(Calls_* calls) {
    atto_event_sourced_store_v1& store = calls->store;
    const auto locks = store.hold();
    delete calls;
}
std::int32_t atto_event_sourced_calls_run_v1(Calls_* calls, const Input* requests, std::int64_t count) try {
    calls->answers.clear();
    std::vector<std::string_view> all;
    for (std::int64_t i = 0; i < count; ++i)
        all.emplace_back(reinterpret_cast<const char*>(requests[i].data), static_cast<std::size_t>(requests[i].length));
    const auto locks = calls->store.hold();
    calls->answers = calls->calls.call(all);
    return 1;
} catch (const std::bad_alloc&) { return 0; }
std::int32_t atto_event_sourced_calls_answer_v1(const Calls_* calls, std::int64_t index, Input* out) {
    const std::string& answer = calls->answers.at(static_cast<std::size_t>(index));
    *out = view(answer);
    return Calls::again(answer);
}
std::int64_t atto_event_sourced_calls_finish_open_v1(Calls_* calls) try {
    const auto locks = calls->store.hold();
    return static_cast<std::int64_t>(calls->calls.finish_open());
} catch (const std::bad_alloc&) { return 0; }  // The next call can have the memory.
