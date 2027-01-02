#pragma once
// Commands that a program sends to its event-sourced actors, and the answers, as text. This
// is the other side of std.distributed.transaction in the shared library.
//
// A text is a list of items: a length in code points, a colon and the item. A request is
// "submit" or "commit", the operation ID, and one item for each command. That item is a list
// too: the namespace, the actor type, the key, the number of the case if the command is an
// enum, and the fields in stored order.
#include "EventSourcedTransactionV1.hpp"

#include <charconv>
#include <list>
#include <map>
#include <memory>

namespace atto::event_sourced_v1 {
/// Opens each actor when its first command comes. Call it from one thread. Every call blocks.
class Calls {
public:
    /// The programs and the store must live longer than this.
    Calls(Storage& store, const Program* const* programs, std::size_t count, std::size_t most_open = 1024, Probe probe = {})
        : store_(store), most_open_(most_open), probe_(std::move(probe)) {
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

    /// "committed", "refused", "conflict", "fault", "unavailable" or "unknown", then a
    /// reason or an empty item, and then two items for each refusal: the number of the
    /// command, from 0, and its reason.
    std::string call(std::string_view request) {
        std::vector<Name> names;
        try {
            return answer(request, names);
        } catch (const Error& error) {
            // No actor has a name yet, so the request itself is wrong.
            return status(names.empty() ? "fault" : "unavailable", error.what());
        }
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
        explicit Known(const Program& program) : program(program), command(program.command_type) {}
        const Program& program;
        Type command;
    };
    struct Open {
        std::unique_ptr<Actor> actor;
        std::list<Name>::iterator used;
    };
    struct Command {
        Name name;
        Bytes encoded;
    };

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
        out.name = {std::string(parts[0]), std::string(parts[1]), std::string(parts[2])};
        const auto known = types_.find({std::get<0>(out.name), std::get<1>(out.name)});
        if (known == types_.end()) fail("UNKNOWN_ACTOR_TYPE");
        (void)Stream{store_.tenant(), std::get<0>(out.name), std::get<1>(out.name), std::get<2>(out.name)}.id();
        const Type& type = known->second.command;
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

    Actor& open(const Name& name) {
        auto found = open_.find(name);
        if (found != open_.end()) {
            used_.splice(used_.end(), used_, found->second.used);
            return *found->second.actor;
        }
        const Program& program = types_.at({std::get<0>(name), std::get<1>(name)}).program;
        auto actor = std::make_unique<Actor>(store_, program, std::get<2>(name), probe_);
        used_.push_back(name);
        return *open_.emplace(name, Open{std::move(actor), std::prev(used_.end())}).first->second.actor;
    }
    void close(const Name& name) {
        const auto found = open_.find(name);
        if (found == open_.end()) return;
        found->second.actor->release();
        const auto used = found->second.used;
        open_.erase(found);
        used_.erase(used);  // `name` can be in this list, so it goes last.
    }

    std::string answer(std::string_view request, std::vector<Name>& names) {
        const auto parts = items(request);
        if (parts.size() < 2 || (parts[0] != "submit" && parts[0] != "commit")) invalid();
        const bool one = parts[0] == "submit";
        if (one && parts.size() != 3) invalid();
        const std::string operation(parts[1]);
        std::vector<Command> commands;
        for (std::size_t i = 2; i < parts.size(); ++i) commands.push_back(command(parts[i]));
        // Before opening anything: a transaction with these is refused anyway.
        if (commands.empty() || commands.size() > MAX_STREAMS) return status("fault", "INVALID_TRANSACTION");
        while (used_.size() > most_open_) close(Name(used_.front()));

        TransactionReply reply;
        std::vector<Transaction::Command> all;
        for (Command& command : commands) {
            names.push_back(command.name);
            // The same actor twice is one entry here, and the transaction refuses it.
            all.push_back({&open(command.name), std::move(command.encoded)});
        }
        if (one) {
            Reply single = all[0].actor->submit(operation, std::move(all[0].command));
            reply.status = single.status;
            reply.detail = single.detail;
            if (single.status == Status::Refused) reply.refusals = {0};
            reply.replies.push_back(std::move(single));
        } else {
            reply = Transaction::commit(operation, std::move(all));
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
        for (const Name& name : names) close(name);
        return status(reply.status == Status::OutcomeUnknown ? "unknown" : "unavailable", at(reply));
    }
    /// The reason, and which command it is about.
    static std::string at(const TransactionReply& reply) {
        return reply.part ? "command " + std::to_string(*reply.part) + ": " + reply.detail : reply.detail;
    }

    Storage& store_;
    std::size_t most_open_;
    Probe probe_;
    std::map<std::pair<std::string, std::string>, Known> types_;
    std::map<Name, Open> open_;
    /// The actor that was used last is at the end.
    std::list<Name> used_;
};
}  // namespace atto::event_sourced_v1
