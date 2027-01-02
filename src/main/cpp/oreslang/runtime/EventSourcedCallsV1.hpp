#pragma once
// What a program asks of its event-sourced actors, and the answers, as text. This
// is the other side of std.distributed.transaction in the shared library.
//
// A text is a list of items: a length in code points, a colon and the item. A request is
// "submit" or "commit", the operation ID, and one item for each command. That item is a list
// too: the namespace, the actor type, the key, the number of the case if the command is an
// enum, and the fields in stored order.
//
// "read" has no operation ID, and each of its items is only the namespace, the actor type and
// the key. The answer is "read", an empty item, and one item for each actor: the number of the
// case if the state is an enum, and the fields in stored order.
#include "EventSourcedJournalsV1.hpp"

#include <charconv>
#include <list>
#include <map>
#include <memory>
#include <set>

namespace atto::event_sourced_v1 {
/// Opens each actor when its first command comes. Call it from one thread. Every call blocks.
/// Requests that come together share one disk write, and each of them still succeeds or
/// fails alone.
class Calls {
public:
    /// The programs and the stores must live longer than this.
    Calls(Storage& store, const Program* const* programs, std::size_t count, std::size_t most_open = 1024, Probe probe = {})
        : Calls(std::vector<Storage*>{&store}, programs, count, most_open, std::move(probe)) {}
    /// Each actor lives in one of the journals, see Journals.
    Calls(std::vector<Storage*> journals, const Program* const* programs, std::size_t count, std::size_t most_open = 1024, Probe probe = {})
        : journals_(std::move(journals), probe, [this](const Bytes& stream) { let_go(stream); }), most_open_(most_open), probe_(std::move(probe)) {
        for (std::size_t i = 0; i < count; ++i) {
            const Program& program = *programs[i];
            if (!types_.try_emplace({program.space, program.actor_type}, program).second) fail("ACTOR_TYPE_TWICE");
        }
    }
    /// The next owner can start at once.
    ~Calls() {
        while (!used_.empty()) close(used_.front());
    }
    Calls(const Calls&) = delete;
    Calls& operator=(const Calls&) = delete;

    /// For a command: "committed", "refused", "conflict", "fault", "unavailable" or "unknown", then a
    /// reason or an empty item, and then two items for each refusal: the number of the
    /// command, from 0, and its reason.
    std::string call(std::string_view request) { return std::move(call(std::vector<std::string_view>{request})[0]); }

    /// The answers, in the order of the requests. Requests for the same actor are done in
    /// their order, and each of them waits for the disk write of the one before.
    std::vector<std::string> call(const std::vector<std::string_view>& requests) {
        std::vector<std::string> answers(requests.size());
        std::vector<Started> waiting;
        for (std::size_t i = 0; i < requests.size(); ++i) {
            Started one;
            one.place = i;
            try {
                read(requests[i], one);
                waiting.push_back(std::move(one));
            } catch (const Error& error) {
                answers[i] = status("fault", error.what());
            }
        }
        while (!waiting.empty()) {
            std::vector<Started> group, later;
            std::set<Name> busy;
            for (Started& one : waiting) {
                bool free = group.size() < MOST_TOGETHER;
                for (const Name& name : one.names) free &= !busy.count(name);
                // Also if it has to wait, so that no later request overtakes it.
                busy.insert(one.names.begin(), one.names.end());
                (free ? group : later).push_back(std::move(one));
            }
            store(group, busy, answers);
            waiting = std::move(later);
        }
        return answers;
    }

    const Journals& journals() const { return journals_; }
    /// See Journals::finish_open(). Call it between other calls, from the same thread.
    std::size_t finish_open() { return journals_.finish_open(); }

    /// Whether another program has one of the actors, or has just taken it. Nothing is stored,
    /// and this lets go of all actors of the request. So the same request can succeed soon.
    static bool again(const std::string& answer) {
        return answer == status("unavailable", "HELD") || answer == status("unavailable", "STALE_EPOCH") || answer == status("unavailable", "STREAM_RESERVED");
    }

    static void put(std::string& out, std::string_view item) {
        std::size_t points = 0;
        for (const char c : item) points += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
        out += std::to_string(points);
        out += ':';
        out += item;
    }

private:
    /// The namespace, the actor type and the key.
    using Name = std::tuple<std::string, std::string, std::string>;
    struct Known {
        explicit Known(const Program& program) : program(program), command(program.command_type), state(program.state_type) {}
        const Program& program;
        Type command, state;
    };
    struct Open {
        std::unique_ptr<Actor> actor;
        std::list<Name>::iterator used;
    };
    struct Command {
        Name name;
        Bytes encoded;
    };
    /// A request on its way to the disk.
    struct Started {
        std::size_t place = 0;
        bool one = false;  // "submit"
        bool reads = false;
        std::string operation;
        std::vector<Name> names;
        std::vector<Bytes> commands;
        std::vector<Machine*> machines;
        std::optional<Transaction> transaction;
        std::optional<Job> job;
        Outcome outcome;
        /// Of the actors. "submit" and "commit" in one journal are one write there.
        std::set<std::size_t> journals;
    };
    static constexpr std::size_t MOST_TOGETHER = 256;

    static std::string status(const char* word, std::string_view reason) {
        std::string out;
        put(out, word);
        put(out, reason);
        return out;
    }
    [[noreturn]] static void invalid() { fail("INVALID_REQUEST"); }

    static std::vector<std::string_view> items(std::string_view text) {
        std::vector<std::string_view> found;
        while (!text.empty()) {
            std::size_t points = 0;
            const auto [colon, code] = std::from_chars(text.data(), text.data() + text.size(), points);
            if (code != std::errc{} || colon == text.data() + text.size() || *colon != ':') invalid();
            text.remove_prefix(static_cast<std::size_t>(colon - text.data()) + 1);
            std::size_t end = 0;
            for (; end < text.size(); ++end) {
                if ((static_cast<unsigned char>(text[end]) & 0xC0) != 0x80 && points-- == 0) break;
            }
            // At the end of the text, no break has counted the last code point.
            if (end == text.size() && points != 0) invalid();
            found.push_back(text.substr(0, end));
            text.remove_prefix(end);
        }
        return found;
    }
    static std::int64_t number(std::string_view text) {
        std::int64_t value = 0;
        const auto [end, code] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (code != std::errc{} || end != text.data() + text.size()) invalid();
        return value;
    }

    Command command(std::string_view text) const {
        const auto parts = items(text);
        if (parts.size() < 4) invalid();
        Command out;
        out.name = name(parts);
        const Type& type = known(out.name).command;
        std::size_t at = 3;
        std::vector<Cell> cells(type.width(), Cell{0, nullptr});
        cells[0].number = 1;
        if (type.is_enum()) cells[0].number = number(parts[at++]);
        const auto* fields = type.fields_of(cells[0].number);
        if (!fields || parts.size() - at != fields->size()) invalid();
        for (std::size_t i = 0; i < fields->size(); ++i) {
            const std::string_view part = parts[at + i];
            Cell& cell = cells[i + 1];
            switch ((*fields)[i].second) {
                case Type::Kind::Int: cell.number = number(part); break;
                case Type::Kind::Bool:
                    if (part != "true" && part != "false") invalid();
                    cell.number = part == "true";
                    break;
                case Type::Kind::Text: cell = {static_cast<std::int64_t>(part.size()), part.data()};
            }
        }
        out.encoded = type.encode(cells.data());
        return out;
    }

    /// The first three items.
    Name name(const std::vector<std::string_view>& parts) const {
        Name out{std::string(parts[0]), std::string(parts[1]), std::string(parts[2])};
        if (!types_.count({std::get<0>(out), std::get<1>(out)})) fail("UNKNOWN_ACTOR_TYPE");
        (void)Stream{journals_.at(place(out)).tenant(), std::get<0>(out), std::get<1>(out), std::get<2>(out)}.id();
        return out;
    }

    std::size_t place(const Name& name) const { return journals_.place(std::get<0>(name), std::get<1>(name), std::get<2>(name)); }

    /// Opens the actors of a group, and gives the reasons for those that it cannot open. This
    /// comes before all commands, because an actor that waits for a decision can close others.
    std::map<Name, std::string> open(const std::vector<Started>& group) {
        open_all(group);
        std::map<Name, std::string> reasons;
        for (int pass = 0; pass < 3; ++pass)
            for (const Started& one : group)
                for (const Name& name : one.names) {
                    const auto found = open_.find(name);
                    if (found != open_.end()) {
                        used_.splice(used_.end(), used_, found->second.used);
                        continue;
                    }
                    if (reasons.count(name)) continue;
                    try {
                        keep(name, journals_.open(place(name), program(name), std::get<2>(name)));
                    } catch (const Error& error) {
                        reasons[name] = error.what();
                    }
                }
        return reasons;
    }
    const Known& known(const Name& name) const { return types_.at({std::get<0>(name), std::get<1>(name)}); }
    const Program& program(const Name& name) const { return known(name).program; }
    /// Another actor waits for a decision of this one, and has to own it for a moment.
    void let_go(const Bytes& stream) {
        for (const auto& [name, one] : open_)
            if (one.actor->machine().stream() == stream) return close(name);
    }
    Actor& keep(const Name& name, std::unique_ptr<Actor> actor) {
        used_.push_back(name);
        return *open_.emplace(name, Open{std::move(actor), std::prev(used_.end())}).first->second.actor;
    }
    /// Opens the actors of a group with one disk write in each journal. Those that it cannot
    /// open are left to open(), which also gives the reason. The same for those that wait for
    /// a transaction: that needs more than one write.
    void open_all(const std::vector<Started>& group) {
        std::map<std::size_t, std::map<Name, std::unique_ptr<Actor>>> opened;
        for (const Started& one : group)
            for (const Name& name : one.names)
                if (!open_.count(name)) opened[place(name)].try_emplace(name);
        for (auto& [journal, actors] : opened) open_all(journals_.at(journal), actors);
    }
    void open_all(Storage& store, std::map<Name, std::unique_ptr<Actor>>& opened) {
        if (opened.size() < 2) return;
        std::vector<std::function<void()>> works;
        for (auto& one : opened)
            works.push_back([&] {
                try {
                    auto actor = std::make_unique<Actor>(store, program(one.first), std::get<2>(one.first), probe_);
                    if (!store.in_doubt(actor->machine().stream())) one.second = std::move(actor);
                    else actor->release();
                } catch (const Error&) {
                }
            });
        try {
            store.together(works);
        } catch (const Error&) {
            return;  // None of them is surely the owner.
        }
        for (auto& [name, actor] : opened)
            if (actor) keep(name, std::move(actor));
    }
    void close(const Name& name) {
        const auto found = open_.find(name);
        if (found == open_.end()) return;
        found->second.actor->release();
        const auto used = found->second.used;
        open_.erase(found);
        used_.erase(used);  // `name` can be in this list, so it goes last.
    }

    void read(std::string_view request, Started& out) const {
        const auto parts = items(request);
        if (!parts.empty() && parts[0] == "read") {
            out.reads = true;
            for (std::size_t i = 1; i < parts.size(); ++i) {
                const auto one = items(parts[i]);
                if (one.size() != 3) invalid();
                out.names.push_back(name(one));
            }
            if (out.names.empty() || out.names.size() > MAX_STREAMS) fail("INVALID_READ");
            return;
        }
        if (parts.size() < 2 || (parts[0] != "submit" && parts[0] != "commit")) invalid();
        out.one = parts[0] == "submit";
        if (out.one && parts.size() != 3) invalid();
        out.operation = parts[1];
        for (std::size_t i = 2; i < parts.size(); ++i) {
            Command one = command(parts[i]);
            out.names.push_back(std::move(one.name));
            out.commands.push_back(std::move(one.encoded));
        }
        // Before opening anything: a transaction with these is refused anyway.
        if (out.names.empty() || out.names.size() > MAX_STREAMS) fail("INVALID_TRANSACTION");
        for (const Name& name : out.names) out.journals.insert(place(name));
    }

    /// Lets the actors decide. Returns an answer if there is nothing to store.
    std::optional<std::string> begin(Started& one, const std::map<Name, std::string>& reasons) {
        for (const Name& name : one.names) {
            const auto found = open_.find(name);
            if (found != open_.end()) {
                // The same actor twice is one entry here, and the transaction refuses it.
                one.machines.push_back(&found->second.actor->machine_);
                continue;
            }
            const auto known = reasons.find(name);
            const std::string reason = known == reasons.end() ? "STALE_EPOCH" : known->second;
            // If two programs each kept one actor and waited for the other one, both would wait.
            for (const Name& other : one.names) close(other);
            return status("unavailable", reason);
        }
        if (one.reads) return states(one);
        if (one.journals.size() > 1) {
            std::vector<Transaction::Command> commands;
            for (std::size_t i = 0; i < one.names.size(); ++i) commands.push_back({open_.at(one.names[i]).actor.get(), std::move(one.commands[i])});
            return end(one, journals_.commit(one.operation, commands));
        }
        if (one.one) {
            auto step = one.machines[0]->begin(one.operation, std::move(one.commands[0]));
            if (auto* reply = std::get_if<Reply>(&step)) return end(one, alone(std::move(*reply)));
            one.job = std::move(std::get<Job>(step));
        } else {
            one.transaction.emplace(one.machines);
            auto step = one.transaction->begin(one.operation, std::move(one.commands));
            if (auto* reply = std::get_if<TransactionReply>(&step)) return end(one, std::move(*reply));
            one.job = std::move(std::get<Job>(step));
        }
        return std::nullopt;
    }

    /// The actors waited for no transaction when they were opened. So if this program still
    /// owns all of them now, nobody has changed any of them since the last one was opened, and
    /// these are their states at one moment.
    std::string states(const Started& one) {
        std::map<std::size_t, std::vector<Part>> owned;
        for (const Name& name : std::set<Name>(one.names.begin(), one.names.end())) {
            const Machine& machine = open_.at(name).actor->machine();
            owned[place(name)].push_back({machine.stream(), machine.epoch(), {}});
        }
        try {
            for (auto& [journal, parts] : owned) {
                // Storage has no question for the owner alone, and answers this one only to the
                // owner. No command has this ID.
                const std::string nothing = "read " + hex(digest("atto-read-v1", parts[0].stream, parts[0].epoch));
                for (Part& part : parts) part.append.operation = nothing;
                Storage& store = journals_.at(journal);
                if (parts.size() == 1) (void)store.find_operation(parts[0].stream, parts[0].epoch, nothing, {});
                else (void)store.find_operation_all(parts);
            }
        } catch (const Error& error) {
            for (const Name& name : one.names) close(name);
            return status("unavailable", error.what());
        }
        std::string out = status("read", "");
        for (const Name& name : one.names) put(out, shown(known(name).state, open_.at(name).actor->machine().state()));
        return out;
    }
    static std::string shown(const Type& type, const Bytes& state) {
        const Value value = type.decode(state);
        std::string out;
        if (type.is_enum()) put(out, std::to_string(value.cells[0].number));
        const auto& fields = *type.fields_of(value.cells[0].number);
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const Cell& cell = value.cells[i + 1];
            switch (fields[i].second) {
                case Type::Kind::Int: put(out, std::to_string(cell.number)); break;
                case Type::Kind::Bool: put(out, cell.number ? "true" : "false"); break;
                case Type::Kind::Text: put(out, {cell.number ? cell.text : "", static_cast<std::size_t>(cell.number)});
            }
        }
        return out;
    }

    /// Different actors, so none of these depends on what another one stores.
    void store(std::vector<Started>& group, const std::set<Name>& busy, std::vector<std::string>& answers) {
        try {
            store_all(group, busy, answers);
        } catch (...) {
            // Out of memory. An actor that waits for its answer could do nothing else.
            for (const Started& one : group) for (const Name& name : one.names) close(name);
            throw;
        }
    }
    void store_all(std::vector<Started>& group, const std::set<Name>& busy, std::vector<std::string>& answers) {
        for (auto next = used_.begin(); next != used_.end() && used_.size() > most_open_;) {
            const Name name = *next++;
            if (!busy.count(name)) close(name);
        }
        const auto reasons = open(group);
        std::map<std::size_t, std::vector<Started*>> jobs;
        for (Started& one : group) {
            // Those in several journals need several steps, so they come after the others.
            if (one.journals.size() > 1) continue;
            if (auto answer = begin(one, reasons)) answers[one.place] = std::move(*answer);
            else jobs[*one.journals.begin()].push_back(&one);
        }
        for (const auto& [journal, some] : jobs) store_all(journals_.at(journal), some, answers);
        for (Started& one : group)
            if (one.journals.size() > 1) answers[one.place] = *begin(one, reasons);
    }
    /// All of them are in one journal.
    void store_all(Storage& store, const std::vector<Started*>& jobs, std::vector<std::string>& answers) {
        std::vector<std::function<void()>> works;
        for (Started* one : jobs) works.push_back([&store, one] { one->outcome = perform(store, *one->job); });
        bool failed = jobs.size() < 2, unknown = false;  // One job alone needs no group.
        if (!failed) {
            if (probe_) for (const Started* one : jobs) probe_("before-append", one->operation);
            try {
                store.together(works);
            } catch (const Error& error) {
                failed = true;
                unknown = std::string_view(error.what()) == "COMMIT_FAILED";
            }
            if (probe_ && !failed) for (const Started* one : jobs) probe_("after-commit", one->operation);
        }
        for (Started* one : jobs) {
            // After a failed group, each of them finds out alone what is stored.
            if (failed) one->outcome = perform(store, *one->job, probe_, unknown);
            answers[one->place] = end(*one, one->one ? alone(one->machines[0]->finish(std::move(one->outcome)))
                                                     : one->transaction->finish(std::move(one->outcome)));
        }
    }

    static TransactionReply alone(Reply single) {
        TransactionReply reply{single.status, {}, single.detail, {}};
        if (single.status == Status::Refused) reply.refusals = {0};
        reply.replies.push_back(std::move(single));
        return reply;
    }

    std::string end(const Started& one, const TransactionReply& reply) {
        // An actor can have a problem of its own after the answer is stored.
        for (const Name& name : one.names) {
            const auto found = open_.find(name);
            if (found != open_.end() && found->second.actor->machine().stopped()) close(name);
        }
        switch (reply.status) {
            case Status::Committed: return status("committed", "");
            case Status::Conflict: return status("conflict", "");
            case Status::Fault: return status("fault", at(reply));
            case Status::Refused: {
                std::string out = status("refused", "");
                for (const std::size_t i : reply.refusals) {
                    put(out, std::to_string(i));
                    put(out, reply.replies[i].detail);
                }
                return out;
            }
            case Status::Stale:
            case Status::Unavailable:
            case Status::OutcomeUnknown: break;
        }
        // These actors take no more commands. The next call opens them again, and that also
        // settles what is stored.
        for (const Name& name : one.names) close(name);
        if (reply.status == Status::Stale || reply.detail == "STREAM_RESERVED") return status("unavailable", reply.detail);
        return status(reply.status == Status::OutcomeUnknown ? "unknown" : "unavailable", at(reply));
    }
    /// The reason, and which command it is about.
    static std::string at(const TransactionReply& reply) {
        return reply.part ? "command " + std::to_string(*reply.part) + ": " + reply.detail : reply.detail;
    }

    Journals journals_;
    std::size_t most_open_;
    Probe probe_;
    std::map<std::pair<std::string, std::string>, Known> types_;
    std::map<Name, Open> open_;
    /// The actor that was used last is at the end.
    std::list<Name> used_;
};
}  // namespace atto::event_sourced_v1
