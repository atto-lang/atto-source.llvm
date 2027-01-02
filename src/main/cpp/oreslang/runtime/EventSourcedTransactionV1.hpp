#pragma once
// One command for each of several event-sourced actors, stored in one commit. Either all
// of the actors change or none does, also after a crash.
//
// Transaction::begin and finish never block, like those of Machine. Transaction::commit
// does everything on the calling thread.
#include "EventSourcedActorV1.hpp"

namespace atto::event_sourced_v1 {
struct TransactionReply {
    /// Refused if at least one actor said no. Then no actor has changed, and this answer is
    /// stored like the refusal of one command.
    Status status;
    /// The first actor that said no or has the problem, if it is one of them.
    std::optional<std::size_t> part;
    /// Its reason, or a code.
    std::string detail;
    /// One for each actor, if the transaction is stored. In a refused one, all of them are
    /// Refused, and `detail` is empty for an actor that would have said yes.
    std::vector<Reply> replies;
    /// Every actor that said no, in the order of the commands.
    std::vector<std::size_t> refusals = {};
};

/// All actors must use the same Storage. They are different actors, and there are at most
/// MAX_STREAMS. Until finish(), they can do nothing else.
class Transaction {
public:
    explicit Transaction(std::vector<Machine*> machines) : machines_(std::move(machines)) {}

    /// Lets every actor decide its own command. To retry, use the same operation ID, the
    /// same actors and the same commands. The order does not matter.
    std::variant<TransactionReply, Job> begin(const std::string& operation, std::vector<Bytes> commands) {
        if (machines_.empty() || machines_.size() > MAX_STREAMS || commands.size() != machines_.size()) return invalid({}, "INVALID_TRANSACTION");
        for (std::size_t i = 0; i < machines_.size(); ++i)
            for (std::size_t j = 0; j < i; ++j)
                if (machines_[i] == machines_[j] || machines_[i]->stream() == machines_[j]->stream()) return invalid(i, "SAME_ACTOR_TWICE");
        Job all;
        all.kind = Job::Kind::AppendAll;
        all.append.operation = operation;
        fault_.reset();
        bool refused = false;
        for (std::size_t i = 0; i < machines_.size(); ++i) {
            auto step = machines_[i]->begin(operation, std::move(commands[i]));
            if (auto* reply = std::get_if<Reply>(&step)) return TransactionReply{reply->status, i, reply->detail, {}};
            Job& one = std::get<Job>(step);
            if (one.kind == Job::Kind::Lookup && !fault_) fault_ = TransactionReply{Status::Fault, i, machines_[i]->finish({}).detail, {}};
            refused |= Machine::refused(one.append.reply);
            all.parts.push_back({std::move(one.stream), one.epoch, std::move(one.append)});
        }
        const Bytes request = name(all.parts);
        for (std::size_t i = 0; i < all.parts.size(); ++i) {
            Append& append = all.parts[i].append;
            append.request = request;
            if (refused && !Machine::refused(append.reply)) machines_[i]->give_way(append);
        }
        if (!fault_ && !fit_together(all.parts)) fault_ = TransactionReply{Status::Fault, {}, "TOO_LARGE", {}};
        if (!fault_) return all;
        // Nothing is stored now, but an earlier attempt can be.
        all.kind = Job::Kind::LookupAll;
        for (std::size_t i = 0; i < all.parts.size(); ++i) machines_[i]->give_way(all.parts[i].append);
        return all;
    }

    TransactionReply finish(Outcome outcome) {
        if (outcome.error.empty() && !outcome.receipts) return *fault_;
        if (!outcome.error.empty()) {
            if (outcome.error == "NOT_SUPPORTED") return {Status::Fault, {}, outcome.error, {}};
            // The problem of one actor does not stop the others, unless nobody knows what
            // is stored.
            const auto only = outcome.unknown ? std::nullopt : outcome.part;
            Status status = Status::Unavailable;
            for (std::size_t i = 0; i < machines_.size(); ++i)
                if (!only || *only == i) status = machines_[i]->finish(outcome).status;
            return {status, only, outcome.error, {}};
        }
        TransactionReply all{Status::Committed, {}, "", {}};
        for (std::size_t i = 0; i < machines_.size(); ++i) {
            Receipt& receipt = (*outcome.receipts)[i];
            const bool refused = Machine::refused(receipt.reply);
            Outcome one;
            one.receipt = std::move(receipt);
            all.replies.push_back(machines_[i]->finish(std::move(one)));
            if (refused) all.refusals.push_back(i);
            if (refused && !all.part) {
                all.part = i;
                all.detail = all.replies.back().detail;
            }
            if (all.status != Status::Unavailable && all.replies.back().status != Status::Committed) all.status = all.replies.back().status;
        }
        return all;
    }

    struct Command {
        Actor* actor;
        /// Encoded, as for Actor::submit.
        Bytes command;
    };
    static TransactionReply commit(const std::string& operation, std::vector<Command> commands) {
        std::vector<Machine*> machines;
        std::vector<Bytes> encoded;
        for (Command& one : commands) {
            if (&one.actor->store_ != &commands[0].actor->store_) return invalid(machines.size(), "DIFFERENT_STORES");
            machines.push_back(&one.actor->machine_);
            encoded.push_back(std::move(one.command));
        }
        Transaction transaction(std::move(machines));
        auto step = transaction.begin(operation, std::move(encoded));
        if (auto* reply = std::get_if<TransactionReply>(&step)) return std::move(*reply);
        return transaction.finish(perform(commands[0].actor->store_, std::get<Job>(step), commands[0].actor->probe_));
    }

private:
    friend class Journals;
    static TransactionReply invalid(std::optional<std::size_t> part, const char* code) { return {Status::Fault, part, code, {}}; }

    /// What the transaction asks of whom, in any order: the digest named
    /// `atto-transaction-v1` over each stream and its own request, sorted by stream.
    static Bytes name(const std::vector<Part>& parts) {
        std::vector<std::pair<Bytes, Bytes>> sorted;
        for (const Part& part : parts) sorted.emplace_back(part.stream, part.append.request);
        std::sort(sorted.begin(), sorted.end());
        std::vector<Bytes> flat;
        for (auto& one : sorted) {
            flat.push_back(std::move(one.first));
            flat.push_back(std::move(one.second));
        }
        const Digest all = digest_all("atto-transaction-v1", flat);
        return Bytes(all.begin(), all.end());
    }

    std::vector<Machine*> machines_;
    std::optional<TransactionReply> fault_;
};
}  // namespace atto::event_sourced_v1
