// Answers the requests of event_sourced_calls_v1_host.cpp through the C interface, as Calls
// does it in C++. Only event_sourced_journals_v1.test.mjs uses it.
#pragma once
#include "EventSourcedJournalsV1.hpp"

// As a group of computers that has no majority at the moment.
static int busy = 0;
struct Journal : atto::event_sourced_v1::Store {
    using Store::Store;
    static void ask() { if (busy && --busy == 0) atto::event_sourced_v1::fail("NO_MAJORITY"); }
    atto::event_sourced_v1::Settled prepare(const atto::event_sourced_v1::Part& part, const atto::event_sourced_v1::Bytes& home) override { return ask(), Store::prepare(part, home); }
    atto::event_sourced_v1::Receipt cancel(const atto::event_sourced_v1::Bytes& stream, std::int64_t epoch, const atto::event_sourced_v1::TransactionName& name,
                                           const atto::event_sourced_v1::Bytes& reply) override { return ask(), Store::cancel(stream, epoch, name, reply); }
};
#define ATTO_EVENT_SOURCED_FILE Journal
#define ATTO_EVENT_SOURCED_NODES "event_sourced_calls_v1_c_nodes.hpp"
#define ATTO_EVENT_SOURCED_PROBE probe_
static atto::event_sourced_v1::Probe probe_;
#include "EventSourcedHostV1.cpp"

namespace c_host {
inline Input in(const std::string& of) { return {reinterpret_cast<const std::uint8_t*>(of.data()), static_cast<std::int64_t>(of.size())}; }
inline Input in(const Bytes& of) { return {of.data(), static_cast<std::int64_t>(of.size())}; }

class Calls {
public:
    Calls(const std::vector<std::string>& files, std::vector<const Program*> programs, Probe probe) : programs_(std::move(programs)) {
        probe_ = std::move(probe);
        char error[512];
        std::vector<Input> paths;
        for (const std::string& file : files) paths.push_back(in(file));
        const std::string tenant = "default";
        const auto count = static_cast<std::int64_t>(paths.size());
        store_ = count == 1 ? atto_event_sourced_store_open_v1(paths[0], in(tenant), error)
                 : std::getenv("ES_NODES") ? atto_event_sourced_store_open_several_nodes_v1(paths.data(), count, error)
                                           : atto_event_sourced_store_open_several_v1(paths.data(), count, in(tenant), error);
        if (!store_) fail(error);
    }
    ~Calls() {
        while (!open_.empty()) close(open_.begin()->first);
        atto_event_sourced_store_close_v1(store_);
    }
    std::int64_t finish_open() { return atto_event_sourced_store_finish_open_v1(store_); }

    std::string call(const std::string& request) {
        const auto parts = items(request);
        const std::string& operation = parts.at(1);
        std::vector<std::string> names;
        std::vector<Bytes> commands;
        std::vector<Actor_*> actors;
        for (std::size_t i = 2; i < parts.size(); ++i) {
            const auto fields = items(parts[i]);
            names.push_back(fields.at(2));
            commands.push_back(encode(program(fields), fields));
            std::string why;
            actors.push_back(open(names.back(), program(fields), why));
            if (actors.back()) continue;
            for (const std::string& name : names) close(name);
            return answer("unavailable", why);
        }
        if (parts[0] == "submit") {
            for (auto more = atto_event_sourced_submit_v1(actors[0], in(operation), in(commands[0])); more; more = atto_event_sourced_next_v1(actors[0])) atto_event_sourced_work_v1(actors[0]);
            atto_event_sourced_reply_v1_t said;
            atto_event_sourced_reply_v1(actors[0], &said);
            return end(names, said.status, "", said.status == 1 ? item("0") + item(text(said.detail)) : "", text(said.detail));
        }
        std::vector<Input> views;
        for (const Bytes& one : commands) views.push_back(in(one));
        auto* all = atto_event_sourced_transaction_new_v1(actors.data(), static_cast<std::int64_t>(actors.size()));
        for (auto more = atto_event_sourced_transaction_commit_v1(all, in(operation), views.data()); more; more = atto_event_sourced_transaction_next_v1(all)) atto_event_sourced_transaction_work_v1(all);
        atto_event_sourced_transaction_reply_v1_t said;
        atto_event_sourced_transaction_reply_v1(all, &said);
        std::string refusals;
        if (said.status == 1)
            for (std::size_t i = 0; i < actors.size(); ++i) {
                atto_event_sourced_reply_v1_t one;
                atto_event_sourced_reply_v1(actors[i], &one);
                if (one.detail.length > 0) refusals += item(std::to_string(i)) + item(text(one.detail));
            }
        const std::string where = said.part >= 0 ? "command " + std::to_string(said.part) + ": " : "", out = end(names, said.status, where, refusals, text(said.detail));
        atto_event_sourced_transaction_free_v1(all);
        return out;
    }

private:
    static std::string item(const std::string& one) { return std::to_string(one.size()) + ":" + one; } // ASCII only.
    static std::string answer(const std::string& word, const std::string& reason) { return item(word) + item(reason); }
    static std::vector<std::string> items(const std::string& all) {
        std::vector<std::string> out;
        for (std::size_t at = 0; at < all.size();) {
            const std::size_t colon = all.find(':', at), length = std::stoul(all.substr(at, colon - at));
            out.push_back(all.substr(colon + 1, length));
            at = colon + 1 + length;
        }
        return out;
    }
    const Program& program(const std::vector<std::string>& fields) const {
        for (const Program* one : programs_) if (fields.at(0) == one->space && fields.at(1) == one->actor_type) return *one;
        fail("UNKNOWN_ACTOR_TYPE");
    }
    static Bytes encode(const Program& program, const std::vector<std::string>& fields) {
        const Type type(program.command_type);
        std::vector<Cell> cells(type.width(), Cell{0, nullptr});
        cells[0].number = std::stoll(fields.at(3));
        const auto* kinds = type.fields_of(cells[0].number);
        for (std::size_t i = 0; i < kinds->size(); ++i) {
            const std::string& value = fields.at(4 + i);
            if ((*kinds)[i].second == Type::Kind::Text) cells[i + 1] = {static_cast<std::int64_t>(value.size()), value.data()};
            else cells[i + 1].number = std::stoll(value);
        }
        return type.encode(cells.data());
    }

    Actor_* open(const std::string& name, const Program& program, std::string& why) {
        if (const auto found = open_.find(name); found != open_.end()) return found->second;
        char error[64];
        Actor_* actor = atto_event_sourced_actor_new_v1(store_, &program, in(name), error);
        if (!actor) return why = error, nullptr;
        for (auto more = atto_event_sourced_open_v1(actor); more; more = atto_event_sourced_next_v1(actor)) atto_event_sourced_work_v1(actor);
        atto_event_sourced_reply_v1_t said;
        atto_event_sourced_reply_v1(actor, &said);
        if (said.status == 0) return open_[name] = actor;
        why = text(said.detail);
        atto_event_sourced_actor_free_v1(actor);
        return nullptr;
    }
    void close(const std::string& name) {
        const auto found = open_.find(name);
        if (found == open_.end()) return;
        for (auto more = atto_event_sourced_release_v1(found->second); more; more = atto_event_sourced_next_v1(found->second)) atto_event_sourced_work_v1(found->second);
        atto_event_sourced_actor_free_v1(found->second);
        open_.erase(found);
    }
    std::string end(const std::vector<std::string>& names, std::int32_t status, const std::string& where, const std::string& refusals, const std::string& detail) {
        for (const std::string& name : names)
            if (const auto found = open_.find(name); found != open_.end() && atto_event_sourced_stopped_v1(found->second)) close(name);
        switch (static_cast<Status>(status)) {
            case Status::Committed: return answer("committed", "");
            case Status::Refused: return answer("refused", "") + refusals;
            case Status::Conflict: return answer("conflict", "");
            case Status::Fault: return answer("fault", where + detail);
            default: break;
        }
        for (const std::string& name : names) close(name);
        const bool other = static_cast<Status>(status) == Status::Stale || detail == "STREAM_RESERVED";
        return answer(static_cast<Status>(status) == Status::OutcomeUnknown ? "unknown" : "unavailable", other ? detail : where + detail);
    }

    std::vector<const Program*> programs_;
    atto_event_sourced_store_v1* store_;
    std::map<std::string, Actor_*> open_;
};
}  // namespace c_host
