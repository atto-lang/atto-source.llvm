#pragma once
// One command for each of several event-sourced actors that live in different journals. All
// of them change, or none does, also after a crash of the program or of a journal.
//
// One of the actors is the home, and its receipt is the decision. So there is no separate
// coordinator that could be lost. The steps are in EventSourcedStorageV2.hpp.
//
// - The home is the first actor by journal and then by stream. So two transactions over the
//   same actors have the same home, and do not wait for each other.
// - If an attempt cannot be finished, the home cancels it for good. A repeat with the same
//   operation ID is then the next attempt, with an ID of its own in the journals.
// - An actor that waits for a decision gets it when someone opens it. If the home has not
//   decided, that one becomes the owner of the home and cancels there.
// - Programs also look for actors that wait, and do the same for those that nobody opens.
//
// The actors need not see the change at the same moment.
#include "EventSourcedTransactionV1.hpp"

#include <functional>
#include <map>
#include <memory>
#include <tuple>

namespace atto::event_sourced_v1 {
/// Call it from one thread. Every call blocks.
class Journals {
public:
    /// The order is part of what is stored, so it must always be the same. See place().
    /// `let_go` must release the actor with this stream, if the caller has it open. Or the
    /// caller keeps it, and `epoch_of` gives the epoch of an open actor, or 0. Then the
    /// actor can go on, because a cancellation does not change its version. It must give 0 for
    /// an actor that has stopped, or if nobody knows what storage did for it.
    explicit Journals(std::vector<Storage*> all, Probe probe = {}, std::function<void(const Bytes&)> let_go = {},
                      std::function<std::int64_t(const Bytes&)> epoch_of = {})
        : all_(std::move(all)), probe_(std::move(probe)), let_go_(std::move(let_go)), epoch_of_(std::move(epoch_of)) {
        if (all_.empty() || all_.size() > MAX_JOURNALS) fail("INVALID_JOURNALS");
    }

    std::size_t size() const { return all_.size(); }
    Storage& at(std::size_t journal) const { return *all_.at(journal); }

    /// The journal of an actor. It depends on the number of journals, so an actor would get
    /// lost if that changed. number() checks that it has not.
    std::size_t place(const std::string& space, const std::string& actor_type, const std::string& key) const {
        const Digest name = digest("atto-journal-place-v1", space, actor_type, key);
        std::uint64_t first = 0;
        for (std::size_t i = 0; i < 8; ++i) first = first << 8 | name[i];
        return static_cast<std::size_t>(first % all_.size());
    }

    /// Writes into each journal which one it is, and of how many. Throws JOURNAL_ORDER if it
    /// was another one before, and HELD if another program does this at the moment.
    ///
    /// A group of computers needs all of its nodes for its first transaction. So this does one
    /// that changes nothing, and after that a majority is enough. With one journal, a program
    /// also starts without it, because commands for one actor need no transaction.
    void number() const {
        if (all_.size() > 1)
            for (Storage* one : all_) one->one_of_several();
        for (std::size_t i = 0; i < all_.size(); ++i) {
            Storage& store = *all_[i];
            const Bytes stream = Stream{store.tenant(), "atto.journals", "Place", "place"}.id();
            const std::string place = std::to_string(i + 1) + " of " + std::to_string(all_.size());
            Append append;
            append.operation = "place";
            append.request.assign(place.begin(), place.end());
            append.reply = {1};
            const Taken owner = store.take(stream);
            try {
                sure([&] { return store.append(stream, owner.epoch, append); });
                try {
                    sure([&] { return store.cancel(stream, owner.epoch, {"no transaction", {}}, {1}); });
                } catch (const Error& error) {
                    if (all_.size() > 1 || std::string_view(error.what()) != "JOURNAL_OUTDATED") throw;
                }
            } catch (const Error& error) {
                store.release(stream, owner.epoch);
                if (std::string_view(error.what()) == "OPERATION_CONFLICT") fail("JOURNAL_ORDER: this is not journal " + place);
                throw;
            }
            store.release(stream, owner.epoch);
        }
    }

    /// Opens an actor. If it waits for a transaction, that ends first. Do not call this
    /// inside of Storage::together().
    std::unique_ptr<Actor> open(std::size_t journal, const Program& program, const std::string& key) const {
        for (int tries = 0; tries < 3; ++tries) {
            auto actor = std::make_unique<Actor>(at(journal), program, key, probe_);
            try {
                if (!settle(actor->store_, actor->machine_.stream(), actor->machine_.epoch())) return actor;
            } catch (...) {
                actor->release();
                throw;
            }
            actor->release();  // It has not seen what was decided.
        }
        fail("STREAM_RESERVED");
    }

    /// The actors come from open(), and nobody else has used their machines. After an answer
    /// other than Committed, Refused, Conflict and Fault, open them again.
    TransactionReply commit(const std::string& operation, const std::vector<Transaction::Command>& commands) const {
        std::vector<Command> all;
        for (const Transaction::Command& one : commands) all.push_back({&one.actor->machine_, &one.actor->store_, &one.command});
        return commit(operation, all);
    }
    /// The same for a caller that has no Actor. The actors waited for nothing when they were
    /// opened, see settle().
    struct Command {
        Machine* machine;
        Storage* store;
        const Bytes* command;
    };
    TransactionReply commit(const std::string& operation, const std::vector<Command>& commands) const {
        std::vector<One> all;
        try {
            for (const Command& one : commands) all.push_back({one.machine, one.store, one.command, number_of(*one.store), {}});
            if (all.empty() || all.size() > MAX_STREAMS) return {Status::Fault, {}, "INVALID_TRANSACTION", {}};
            for (std::size_t i = 0; i < all.size(); ++i)
                for (std::size_t j = 0; j < i; ++j)
                    if (all[i].stream() == all[j].stream()) return {Status::Fault, i, "SAME_ACTOR_TWICE", {}};
            for (std::size_t number = 1; number <= MAX_ATTEMPTS; ++number)
                if (auto reply = attempt(operation, number, all)) return std::move(*reply);
            return {Status::Fault, {}, "TOO_MANY_ATTEMPTS", {}};
        } catch (const Error& error) {
            return stop(all, error.what());
        }
    }

    /// Ends transactions that a program has left open. Call it every few seconds: an actor that
    /// still waits for the same transaction as in the last call is taken, and gets its decision.
    /// So a program that is still working on one has the time in between. If it needs longer, it
    /// loses its actors, and can repeat the transaction.
    ///
    /// Each call looks at some actors of each journal, and the next call goes on after them. A
    /// journal that does not answer is left alone for a few calls, because the caller has other
    /// work to do. Returns how many actors it finished.
    std::size_t finish_open(std::size_t most = 64) {
        if (all_.size() < 2) return 0;
        std::size_t finished = 0;
        looks_.resize(all_.size());
        for (std::size_t i = 0; i < all_.size(); ++i) {
            Look& look = looks_[i];
            if (look.rest > 0) {
                --look.rest;
                continue;
            }
            try {
                finished += finish_open(*all_[i], look, most);
            } catch (const Error&) {
                look.rest = 5;
            }
        }
        return finished;
    }

    /// Ends the transaction that an actor waits for. False if there is none. The caller must own
    /// the actor with this epoch, and must not have read its state yet. After true, it has to
    /// become the owner again.
    bool settle(Storage& store, const Bytes& stream, std::int64_t epoch) const {
        const auto waits = store.in_doubt(stream);
        if (!waits) return false;
        const Bytes& where = waits->home;
        std::size_t journal = 0;
        for (std::size_t i = 0; i < 4 && i < where.size(); ++i) journal = journal << 8 | where[i];
        if (where.size() < 5 || journal >= all_.size()) fail("UNKNOWN_HOME");
        const Bytes home(where.begin() + 4, where.end());
        Storage& decides = at(journal);
        Settled end = decides.decision(home, waits->name);
        if (end.decision == Decision::None) {
            end.receipt = give_up(decides, home, waits->name);
            end.decision = Decision::Cancelled;
        }
        if (end.decision == Decision::Committed) sure([&] { return store.commit_prepared(stream, epoch, waits->name); });
        else sure([&] { return store.cancel(stream, epoch, waits->name, cancelled_reply(end.receipt)); });
        return true;
    }

private:
    struct Look {
        Bytes after;
        std::map<Bytes, TransactionName> seen;
        int rest = 0;
    };
    std::size_t finish_open(Storage& store, Look& look, std::size_t most) const {
        const std::vector<Bytes> streams = store.waiting(look.after, most);
        const bool last = streams.size() < most;
        for (auto old = look.seen.upper_bound(look.after); old != look.seen.end() && (last || old->first <= streams.back());)
            old = std::binary_search(streams.begin(), streams.end(), old->first) ? std::next(old) : look.seen.erase(old);
        std::size_t finished = 0;
        for (const Bytes& stream : streams) {
            look.after = stream;
            const auto waits = store.in_doubt(stream);
            const auto old = look.seen.find(stream);
            if (waits && (old == look.seen.end() || old->second.operation != waits->name.operation || old->second.request != waits->name.request)) {
                look.seen.insert_or_assign(stream, waits->name);
                continue;
            }
            if (waits && !finish(store, stream)) continue;
            finished += waits.has_value();
            look.seen.erase(stream);
        }
        if (last) look.after.clear();
        return finished;
    }
    static constexpr std::size_t MAX_JOURNALS = 1024, MAX_ATTEMPTS = 1000;
    /// Replies of a cancelled transaction. The first is a 4, and the stream and the reason of
    /// each actor that said no. After the second, the operation can be tried again.
    static inline const Bytes REFUSED{4}, GIVEN_UP{5}, OTHER_REFUSED{3};

    struct One {
        Machine* machine;
        Storage* storage;
        const Bytes* command;
        std::size_t journal;
        Part part;
        const Bytes& stream() const { return machine->stream(); }
        Storage& store() const { return *storage; }
    };

    std::size_t number_of(const Storage& store) const {
        const auto found = std::find(all_.begin(), all_.end(), &store);
        if (found == all_.end()) fail("UNKNOWN_JOURNAL");
        return static_cast<std::size_t>(found - all_.begin());
    }
    /// The first attempt has the ID of the operation. The others have a digest, because the ID
    /// can already have the greatest length.
    static std::string name_of(const std::string& operation, std::size_t attempt) {
        return attempt == 1 ? operation : "attempt " + hex(digest("atto-transaction-attempt-v1", operation, static_cast<std::int64_t>(attempt)));
    }
    /// The program can also use the name of an attempt as an operation ID. So they have
    /// different requests.
    static Bytes request_of(const Bytes& request, const std::string& operation, std::size_t attempt) {
        if (attempt == 1) return request;
        const Digest all = digest("atto-transaction-attempt-v1", request, operation, static_cast<std::int64_t>(attempt));
        return Bytes(all.begin(), all.end());
    }

    /// Repeats what can be stored or not, until that is known.
    template <class Work> static auto sure(Work work) -> decltype(work()) {
        for (int attempt = 1;; ++attempt) {
            try {
                return work();
            } catch (const Error& error) {
                if (attempt == 3 || std::string_view(error.what()) != "COMMIT_FAILED") throw;
            }
        }
    }

    Bytes home_of(const One& home) const {
        Bytes out;
        put32(out, home.journal);
        out.insert(out.end(), home.stream().begin(), home.stream().end());
        return out;
    }

    /// Ends the transaction that an actor waits for. False if another program has one of the
    /// actors, or has just taken it.
    bool finish(Storage& store, const Bytes& stream) const {
        try {
            if (let_go_) let_go_(stream);
            const Taken owner = store.take(stream);
            try {
                settle(store, stream, owner.epoch);
            } catch (const Error&) {
                store.release(stream, owner.epoch);
                throw;
            }
            store.release(stream, owner.epoch);
            return true;
        } catch (const Error& error) {
            const std::string_view code = error.what();
            if (code == "HELD" || code == "STALE_EPOCH" || code == "STREAM_RESERVED") return false;
            throw;
        }
    }
    /// The home of a transaction that somebody left open cancels it.
    Receipt give_up(Storage& decides, const Bytes& home, const TransactionName& name) const {
        const auto cancel = [&](std::int64_t epoch) { return sure([&] { return decides.cancel(home, epoch, name, GIVEN_UP); }); };
        // Someone was faster. The next question gets the answer.
        const auto faster = [](const Error& error) { return std::string_view(error.what()) == "OPERATION_CONFLICT" ? "STALE_EPOCH" : error.what(); };
        if (const std::int64_t epoch = epoch_of_ ? epoch_of_(home) : 0) {
            try {
                return cancel(epoch);
            } catch (const Error& error) {
                if (std::string_view(error.what()) != "STALE_EPOCH") fail(faster(error));
                // The caller has lost it to another owner.
            }
        }
        if (let_go_) let_go_(home);
        const Taken owner = decides.take(home);
        try {
            Receipt out = cancel(owner.epoch);
            decides.release(home, owner.epoch);
            return out;
        } catch (const Error& error) {
            decides.release(home, owner.epoch);
            fail(faster(error));
        }
    }
    /// What the others store when the home has cancelled.
    static Bytes cancelled_reply(const Receipt& home) { return home.reply == GIVEN_UP ? GIVEN_UP : OTHER_REFUSED; }

    /// None if an earlier run gave this attempt up.
    std::optional<TransactionReply> attempt(const std::string& operation, std::size_t number, std::vector<One>& all) const {
        const std::string name = name_of(operation, number);
        // Every actor decides. None of them waits for another transaction.
        std::optional<TransactionReply> fault;
        bool refused = false;
        std::vector<Part> parts;
        for (std::size_t i = 0; i < all.size(); ++i) {
            auto step = all[i].machine->begin(name, *all[i].command);
            if (auto* reply = std::get_if<Reply>(&step)) return TransactionReply{reply->status, i, reply->detail, {}};
            Job& job = std::get<Job>(step);
            if (job.kind == Job::Kind::Lookup && !fault) fault = TransactionReply{Status::Fault, i, all[i].machine->finish({}).detail, {}};
            refused |= Machine::refused(job.append.reply);
            parts.push_back({std::move(job.stream), job.epoch, std::move(job.append)});
        }
        const Bytes asked = Transaction::name(parts), request = request_of(asked, operation, number);
        for (std::size_t i = 0; i < all.size(); ++i) {
            parts[i].append.request = request;
            all[i].part = std::move(parts[i]);
        }
        const TransactionName same{name, request_digest(request)};
        const std::size_t first = static_cast<std::size_t>(std::min_element(all.begin(), all.end(), [](const One& a, const One& b) {
            return std::tie(a.journal, a.stream()) < std::tie(b.journal, b.stream());
        }) - all.begin());
        One& home = all[first];

        // Only the owner of the home gets an answer that cannot be old.
        try {
            if (const auto old = home.store().find_operation(home.stream(), home.part.epoch, name, request)) return committed(all.size());
        } catch (const Error& error) {
            if (std::string_view(error.what()) != "OPERATION_CONFLICT") throw;
            Settled old;
            try {
                old = home.store().decision(home.stream(), same);
            } catch (const Error& other) {
                if (std::string_view(other.what()) != "OPERATION_CONFLICT") throw;
                return TransactionReply{Status::Conflict, {}, "OPERATION_CONFLICT", {}};
            }
            if (old.decision != Decision::Cancelled) fail("STALE_EPOCH");  // From a node that is behind.
            if (old.receipt.reply == GIVEN_UP) return std::nullopt;
            // The program that stored it can have ended before the others knew.
            if (auto conflict = tell(all, home, operation, asked, OTHER_REFUSED)) return conflict;
            return refusal(all, old.receipt.reply);
        }
        // The home has cancelled the first attempt, but another actor may not have heard of it.
        // This one has another name, so that actor would accept the operation ID again.
        if (number > 1) {
            if (auto conflict = tell(all, home, operation, asked, GIVEN_UP)) return conflict;
        } else if (fault || refused || all.size() > 2) {
            // If only one actor has to promise, that also finds out if it knows the ID.
            // Otherwise ask before anything is stored.
            const TransactionName id{operation, request_digest(asked)};
            for (std::size_t i = 0; i < all.size(); ++i)
                if (i != first && use(all[i], id, asked) == Use::Other) return conflict_in(i);
        }
        if (fault) return fault;
        if (refused) return refuse(all, home, same, operation, asked);

        // All others promise. Different actors, so they share the disk writes.
        std::vector<std::string> problems(all.size());
        prepare(all, home, problems);
        for (std::size_t i = 0; i < all.size(); ++i) {
            if (problems[i].empty()) continue;
            give_up(all, home, same, problems);
            return ended(all, i, problems[i]);
        }

        if (probe_) probe_("before-decision", name);
        Job decide;
        decide.kind = Job::Kind::Append;
        decide.stream = home.stream();
        decide.epoch = home.part.epoch;
        decide.append = home.part.append;
        Outcome outcome = perform(home.store(), decide);
        if (outcome.unknown) {
            stop(all, outcome.error);
            return TransactionReply{Status::OutcomeUnknown, first, outcome.error, {}};
        }
        if (!outcome.error.empty()) {
            give_up(all, home, same, problems);
            return ended(all, first, outcome.error);
        }
        if (probe_) probe_("after-decision", name);

        // From here on it is committed, whatever happens.
        TransactionReply reply{Status::Committed, {}, "", std::vector<Reply>(all.size())};
        reply.replies[first] = home.machine->finish(std::move(outcome));
        follow(all, home, [&](One& one) {
            Outcome stored;
            stored.receipt = one.store().commit_prepared(one.stream(), one.part.epoch, same);
            stored.receipt->duplicate = false;  // A try before this one can have stored it.
            reply.replies[static_cast<std::size_t>(&one - all.data())] = one.machine->finish(std::move(stored));
        });
        if (probe_) probe_("after-follow", name);
        return reply;
    }

    static TransactionReply conflict_in(std::size_t part) { return {Status::Conflict, part, "OPERATION_CONFLICT", {}}; }

    /// What the actor knows about an operation ID. Other: it has used it for something else.
    enum class Use { New, Same, Other };
    static Use use(const One& one, const TransactionName& name, const Bytes& request) {
        try {
            (void)one.store().find_operation(one.stream(), one.part.epoch, name.operation, request);
            return Use::New;
        } catch (const Error& error) {
            if (std::string_view(error.what()) != "OPERATION_CONFLICT") throw;
        }
        try {
            const Decision old = one.store().decision(one.stream(), name).decision;
            return old == Decision::None ? Use::New : old == Decision::Cancelled ? Use::Same : Use::Other;
        } catch (const Error& error) {
            if (std::string_view(error.what()) != "OPERATION_CONFLICT") throw;
            return Use::Other;
        }
    }
    /// Every other actor stores that the operation ID is used. Only after the home has cancelled
    /// the first attempt. An actor that has used the ID for something else came first, and then
    /// the operation is a conflict, which nobody has heard otherwise: an answer that is for good
    /// waits for this.
    std::optional<TransactionReply> tell(const std::vector<One>& all, const One& home, const std::string& operation, const Bytes& asked, const Bytes& reply) const {
        const TransactionName id{operation, request_digest(asked)};
        for (std::size_t i = 0; i < all.size(); ++i) {
            if (&all[i] == &home) continue;
            const Use before = use(all[i], id, asked);
            if (before == Use::Other) return conflict_in(i);
            if (before == Use::New) sure([&] { return all[i].store().cancel(all[i].stream(), all[i].part.epoch, id, reply); });
        }
        return std::nullopt;
    }

    void prepare(std::vector<One>& all, const One& home, std::vector<std::string>& problems) const {
        const Bytes where = home_of(home);
        const auto one = [&](std::size_t i) {
            problems[i].clear();
            try {
                // It is the only owner, so an answer that is final came from the last try.
                if (all[i].store().prepare(all[i].part, where).decision != Decision::None) problems[i] = "OPERATION_CONFLICT";
            } catch (const Error& error) {
                problems[i] = error.what();
            }
        };
        if (probe_) probe_("before-prepare", home.part.append.operation);
        for (std::size_t i = 0; i < all.size(); ++i)
            if (&all[i] != &home) all[i].machine->promise(all[i].part.append);
        each_journal(all, home, one);
        for (std::size_t i = 0; i < all.size(); ++i)
            for (int again = 0; again < 2 && problems[i] == "COMMIT_FAILED"; ++again) one(i);
        if (probe_) probe_("after-prepare", home.part.append.operation);
    }

    /// Runs the work for every actor but the home, with one disk write in each journal. If
    /// that write fails, the work runs again for each of them.
    void each_journal(const std::vector<One>& all, const One& home, const std::function<void(std::size_t)>& work) const {
        std::map<std::size_t, std::vector<std::size_t>> groups;
        for (std::size_t i = 0; i < all.size(); ++i)
            if (&all[i] != &home) groups[all[i].journal].push_back(i);
        for (const auto& [journal, members] : groups) {
            std::vector<std::function<void()>> works;
            for (const std::size_t i : members) works.push_back([&work, i] { work(i); });
            try {
                if (members.size() == 1) work(members[0]);
                else at(journal).together(works);
            } catch (const Error&) {
                for (const std::size_t i : members) work(i);
            }
        }
    }
    /// The home has decided. An actor that cannot follow now does so when it is opened again.
    void follow(std::vector<One>& all, const One& home, const std::function<void(One&)>& work) const {
        for (One& one : all) {
            if (&one == &home) continue;
            try {
                sure([&] { return work(one), 0; });
            } catch (const Error& error) {
                one.machine->stop(Status::Unavailable, error.what());
            }
        }
    }

    /// Cancels the attempt. Nobody can commit it: only the owner of the home could, and the
    /// next owner would first cancel it too. If the home does not answer now, the others
    /// have to wait until someone opens them again.
    void give_up(std::vector<One>& all, One& home, const TransactionName& name, const std::vector<std::string>& problems) const {
        // It has promised, or nobody knows.
        const auto waits = [&](std::size_t i) { return &all[i] != &home && (problems[i].empty() || problems[i] == "COMMIT_FAILED"); };
        bool decided = false;
        for (std::size_t i = 0; i < all.size(); ++i) decided |= waits(i);
        if (!decided) return;
        try {
            sure([&] { return home.store().cancel(home.stream(), home.part.epoch, name, GIVEN_UP); });
        } catch (const Error&) {
            decided = false;
        }
        for (std::size_t i = 0; i < all.size(); ++i) {
            if (!waits(i)) continue;
            try {
                if (!decided) fail("STREAM_RESERVED");
                sure([&] { return all[i].store().cancel(all[i].stream(), all[i].part.epoch, name, GIVEN_UP); });
            } catch (const Error& error) {
                all[i].machine->stop(Status::Unavailable, error.what());
            }
        }
    }
    /// The answer after give_up().
    TransactionReply ended(std::vector<One>& all, std::size_t part, const std::string& code) const {
        if (code == "OPERATION_CONFLICT") return {Status::Conflict, part, code, {}};
        if (code == "TOO_LARGE" || code == "NOT_SUPPORTED") return {Status::Fault, part, code, {}};
        TransactionReply reply = stop(all, code);
        if (reply.status != Status::Stale) reply.part = part;
        return reply;
    }
    static TransactionReply stop(const std::vector<One>& all, const std::string& code) {
        const Status status = code == "STALE_EPOCH" ? Status::Stale : Status::Unavailable;
        for (const One& one : all) one.machine->stop(status, code);
        return {status, {}, code, {}};
    }

    static TransactionReply committed(std::size_t count) {
        TransactionReply reply{Status::Committed, {}, "", {}};
        for (std::size_t i = 0; i < count; ++i) reply.replies.push_back({Status::Committed, 0, true, {}, ""});
        return reply;
    }

    /// At least one actor said no. That is the answer for good.
    TransactionReply refuse(std::vector<One>& all, One& home, const TransactionName& name, const std::string& operation, const Bytes& asked) const {
        Bytes reply = REFUSED;
        for (const One& one : all) {
            if (!Machine::refused(one.part.append.reply)) continue;
            put_prefixed(reply, one.stream());
            put_prefixed(reply, Bytes(one.part.append.reply.begin() + 5, one.part.append.reply.end()));
        }
        if (probe_) probe_("before-decision", name.operation);
        try {
            reply = sure([&] { return home.store().cancel(home.stream(), home.part.epoch, name, reply); }).reply;
        } catch (const Error& error) {
            return ended(all, static_cast<std::size_t>(&home - all.data()), error.what());
        }
        if (probe_) probe_("after-decision", name.operation);
        if (auto conflict = tell(all, home, operation, asked, OTHER_REFUSED)) return std::move(*conflict);
        return refusal(all, reply);
    }
    static TransactionReply refusal(const std::vector<One>& all, const Bytes& stored) {
        std::size_t at = 1;
        const auto item = [&] {
            std::size_t size = 0;
            if (stored.size() - at < 4) fail("CORRUPT_JOURNAL");
            for (int i = 0; i < 4; ++i) size = size << 8 | stored[at++];
            if (stored.size() - at < size) fail("CORRUPT_JOURNAL");
            const auto from = stored.begin() + static_cast<std::ptrdiff_t>(at);
            at += size;
            return Bytes(from, from + static_cast<std::ptrdiff_t>(size));
        };
        if (stored.empty() || stored[0] != REFUSED[0]) fail("CORRUPT_JOURNAL");
        std::map<Bytes, std::string> reasons;
        while (at < stored.size()) {
            Bytes stream = item();
            const Bytes reason = item();
            reasons[std::move(stream)].assign(reason.begin(), reason.end());
        }
        TransactionReply out{Status::Refused, {}, "", {}};
        for (std::size_t i = 0; i < all.size(); ++i) {
            const auto found = reasons.find(all[i].stream());
            out.replies.push_back({Status::Refused, 0, false, {}, found == reasons.end() ? "" : found->second});
            if (found == reasons.end()) continue;
            out.refusals.push_back(i);
            if (!out.part) {
                out.part = i;
                out.detail = found->second;
            }
        }
        if (out.refusals.empty()) fail("CORRUPT_JOURNAL");
        return out;
    }

    std::vector<Storage*> all_;
    Probe probe_;
    std::function<void(const Bytes&)> let_go_;
    std::function<std::int64_t(const Bytes&)> epoch_of_;
    std::vector<Look> looks_;  // One for each journal.
};
}  // namespace atto::event_sourced_v1
