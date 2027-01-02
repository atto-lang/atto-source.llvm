#pragma once
// One event-sourced durable actor: recovery, and one command at a time.
// The program is LLVM code from `atto-llvm --event-sourced-actor-v1`.
//
// Machine never blocks. It says what storage must do, as a Job, and continues with the
// Outcome. perform() does the Job, and it blocks until the data is on disk.
// EventSourcedServiceV1.hpp runs the two on different pools of the actor runtime.
// Actor calls one after the other, for hosts that may block.
#include "EventSourcedStorageV2.hpp"

#include <functional>
#include <variant>

namespace atto::event_sourced_v1 {
/// A start never applies many more events than this.
inline constexpr std::int64_t SNAPSHOT_EVERY = 100;

/// What the compiler exports as `atto_event_sourced_program_v1`. Functions return 0,
/// 1 for an int overflow, 2 for an unknown case, and decide returns 3 to refuse.
struct Program {
    std::int64_t version;
    const char *space, *actor_type, *state_type, *command_type, *event_type;
    /// Null if the actor publishes nothing. Then `effects` is null too.
    const char* effect_type;
    const std::uint8_t* replay_rules;
    std::int32_t (*initial)(Cell* state);
    std::int32_t (*decide)(const Cell* state, const Cell* command, Cell* events_or_reason, std::int64_t* count);
    std::int32_t (*apply_event)(const Cell* state, const Cell* event, Cell* next);
    std::int32_t (*effects)(const Cell* after, const Cell* event, Cell* effects, std::int64_t* count);
};

enum class Status {
    Committed,
    /// The actor said no. This answer is stored, so the same operation ID always gets it.
    Refused,
    /// The operation ID belongs to a different command.
    Conflict,
    /// The command is invalid, or the program failed on it. Nothing is stored.
    Fault,
    /// Another owner has the actor.
    Stale,
    /// The command is stored or not. Open the actor again and retry to find out.
    OutcomeUnknown,
    Unavailable
};

struct Reply {
    Status status;
    /// The version after the command, if it is stored.
    std::int64_t version = 0;
    bool duplicate = false;
    /// The encoded state after the command. A duplicate does not have it.
    std::optional<Bytes> state;
    std::string detail;
};

/// Called just before and just after a command is stored. For tests.
using Probe = std::function<void(const char* when, const std::string& operation)>;

/// Work for storage. It holds copies only, so another thread can do it.
struct Job {
    enum class Kind { Take, Read, Pending, Append, Lookup, Save, Confirm, Release, AppendAll, LookupAll } kind;
    Bytes stream;
    std::int64_t epoch = 0;
    /// Where to continue reading events or effects, or the position of an effect.
    std::int64_t position = 0;
    Append append;
    /// For AppendAll and LookupAll, which use nothing else but the operation in `append`.
    std::vector<Part> parts;
};
struct Outcome {
    /// Empty if the job worked.
    std::string error;
    /// The command can be on disk although there is an error.
    bool unknown = false;
    Taken taken;
    Page page;
    std::vector<Effect> pending;
    std::optional<Receipt> receipt;
    /// One for each part.
    std::optional<std::vector<Receipt>> receipts;
    /// Which part has the error, if it is only one.
    std::optional<std::size_t> part;
};

/// Blocks until the work is safe. Never throws Error.
/// `unknown` says that an earlier attempt may have stored this job.
inline Outcome perform(Storage& store, const Job& job, const Probe& probe = {}, bool unknown = false) {
    Outcome out;
    out.unknown = unknown;
    const Append& append = job.append;
    // What an earlier attempt stored is new to the caller. A command that was stored
    // before this one cannot end at this version, unless it has no events.
    const auto ours = [](const Receipt& receipt, const Append& a) { return receipt.version == a.expected + static_cast<std::int64_t>(a.events.size()); };
    for (int attempt = 1;; ++attempt) {
        try {
            switch (job.kind) {
                case Job::Kind::Take: out.taken = store.take(job.stream); break;
                case Job::Kind::Read: out.page = store.read(job.stream, job.epoch, job.position); break;
                case Job::Kind::Pending: out.pending = store.pending(job.stream, job.epoch, job.position); break;
                case Job::Kind::Save: store.save_snapshot(job.stream, job.epoch, append.expected, *append.snapshot); break;
                case Job::Kind::Confirm: store.confirm(job.stream, job.epoch, append.operation, job.position); break;
                case Job::Kind::Release: store.release(job.stream, job.epoch); break;
                case Job::Kind::Lookup: out.receipt = store.find_operation(job.stream, job.epoch, append.operation, append.request); break;
                case Job::Kind::Append:
                    if (probe) probe("before-append", append.operation);
                    out.receipt = store.append(job.stream, job.epoch, append);
                    if (out.unknown && ours(*out.receipt, append)) out.receipt->duplicate = false;
                    if (probe) probe("after-commit", append.operation);
                    break;
                case Job::Kind::LookupAll: out.receipts = store.find_operation_all(job.parts); break;
                case Job::Kind::AppendAll: {
                    if (probe) probe("before-append", append.operation);
                    out.receipts = store.append_all(job.parts);
                    bool all = out.unknown;
                    for (std::size_t i = 0; i < job.parts.size(); ++i) all &= ours((*out.receipts)[i], job.parts[i].append);
                    if (all) for (Receipt& receipt : *out.receipts) receipt.duplicate = false;
                    if (probe) probe("after-commit", append.operation);
                }
            }
            out.error.clear();
            out.part.reset();
            out.unknown = false;
            return out;
        } catch (const PartError& error) {
            out.error = error.what();
            out.part = error.part;
        } catch (const Error& error) {
            out.error = error.what();
            out.part.reset();
        }
        if (job.kind != Job::Kind::Append && job.kind != Job::Kind::AppendAll) return out;
        out.unknown |= out.error == "COMMIT_FAILED";
        // A failed commit can appear in the file later, after a crash. Only a repeat
        // that works settles what happened.
        if (!out.unknown || attempt == 3) return out;
    }
}

/// The actor without its storage. Call it from one thread at a time, and finish each
/// Job before the next call.
class Machine {
public:
    Machine(const Program& program, const std::string& tenant, const std::string& key)
        : program_(check_version(program)), stream_(Stream{tenant, program.space, program.actor_type, key}.id()),
          state_type_(program.state_type), command_type_(program.command_type), event_type_(program.event_type),
          event_digest_(sha256(event_type_.text())), next_(state_type_.width()) {
        if (program.effect_type) effect_type_.emplace(program.effect_type);
        const Digest type = sha256(state_type_.text());
        fit_.assign(program.replay_rules, program.replay_rules + 32);
        fit_.insert(fit_.end(), type.begin(), type.end());
    }

    /// The first job. Then call recover() with each outcome until it returns no job.
    Job open() const { return job(Job::Kind::Take); }

    /// Throws Error if the actor cannot start.
    std::optional<Job> recover(Outcome outcome) {
        if (!outcome.error.empty()) fail(outcome.error);
        switch (step_) {
            case Job::Kind::Take:
                epoch_ = outcome.taken.epoch;
                head_ = outcome.taken.head;
                if (!restore(outcome.taken.snapshot)) {
                    check(program_.initial(next_.data()));
                    state_ = state_type_.decode(state_type_.encode(next_.data()));
                }
                return job(step_ = Job::Kind::Read, version_);
            case Job::Kind::Read:
                for (const Event& event : outcome.page.events) replay(event);
                if (outcome.page.more) return job(Job::Kind::Read, version_);
                if (version_ < head_) fail("CORRUPT_JOURNAL");
                return job(step_ = Job::Kind::Pending);
            default:
                if (outcome.pending.empty()) return std::nullopt;
                const std::int64_t last = outcome.pending.back().entry;
                for (Effect& effect : outcome.pending) published_.push_back(std::move(effect));
                return job(Job::Kind::Pending, last);
        }
    }

    const Bytes& stream() const { return stream_; }
    std::int64_t epoch() const { return epoch_; }
    std::int64_t version() const { return version_; }
    const Bytes& state() const { return state_.bytes; }
    /// How many stored events the start read.
    std::int64_t replayed() const { return replayed_; }

    /// Effects to send since the last call, oldest first. They are all on disk. After a
    /// start, these are the ones that no receiver has confirmed.
    std::vector<Effect> take_effects() { return std::exchange(published_, {}); }

    /// Decides one command. The reply comes now if storage is not needed, and from
    /// finish() otherwise. The state changes only in finish().
    std::variant<Reply, Job> begin(const std::string& operation, Bytes encoded) {
        if (!stopped_.empty()) return Reply{Status::Unavailable, 0, false, {}, stopped_};
        Value command;
        Job job = this->job(Job::Kind::Append);
        try {
            Stream::checked(operation);
            command = command_type_.decode(std::move(encoded));
            const Digest request = sha256(command_type_.identity(command.cells.data()));
            job.append.request.assign(request.begin(), request.end());
        } catch (const Error& error) { return Reply{Status::Fault, 0, false, {}, std::string("INVALID_COMMAND: ") + error.what()}; }
        job.append.operation = operation;
        job.append.expected = version_;
        candidate_ = Candidate();
        try {
            decide(command, job.append);
        } catch (const Error& error) {
            // Nothing is stored, but an earlier attempt of this command can be.
            job.kind = Job::Kind::Lookup;
            candidate_.fault = error.what();
        }
        return job;
    }

    /// True if the actor itself said no, and the reply has its reason.
    static bool refused(const Bytes& reply) { return reply.size() >= 5 && reply[0] == 2; }
    /// Between begin() and finish(): another actor in the same transaction said no, so
    /// this one changes nothing.
    void give_way(Append& append) {
        append.events.clear();
        append.outbox.clear();
        append.snapshot.reset();
        append.reply = OTHER_REFUSED;
        candidate_ = Candidate();
    }
    /// Between begin() and finish(): the change is only promised for now, and a promise
    /// saves no state.
    void promise(Append& append) {
        append.snapshot.reset();
        candidate_.saves = false;
    }
    /// It takes no more commands. Open the actor again.
    bool stopped() const { return !stopped_.empty(); }

    Reply finish(Outcome outcome) {
        const std::string& code = outcome.error;
        if (outcome.unknown) return stop(Status::OutcomeUnknown, code);
        if (code == "OPERATION_CONFLICT") return {Status::Conflict, 0, false, {}, code};
        // The limit of this storage is lower than that of the format.
        if (code == "TOO_LARGE") return {Status::Fault, 0, false, {}, code};
        if (!code.empty()) return stop(code == "STALE_EPOCH" ? Status::Stale : Status::Unavailable, code);
        if (!outcome.receipt) return {Status::Fault, 0, false, {}, candidate_.fault};
        const Receipt& receipt = *outcome.receipt;
        Reply reply{Status::Committed, receipt.version, receipt.duplicate, {}, ""};
        if (receipt.reply == OTHER_REFUSED) reply.status = Status::Refused;
        else if (receipt.reply != ACCEPTED) {
            if (!refused(receipt.reply)) return stop(Status::Unavailable, "CORRUPT_JOURNAL");
            reply.status = Status::Refused;
            reply.detail.assign(receipt.reply.begin() + 5, receipt.reply.end());
        }
        if (receipt.duplicate) return reply;
        version_ = receipt.version;
        if (!candidate_.state.cells.empty()) state_ = std::move(candidate_.state);
        if (candidate_.declares) declare(declared_ + 1, event_digest_);
        if (candidate_.saves) saved_ = version_;
        for (Effect& effect : candidate_.effects) published_.push_back(std::move(effect));
        if (reply.status == Status::Committed) reply.state = state_.bytes;
        return reply;
    }

    /// Says that the receiver has stored an effect. It is not sent again after this.
    /// Receivers can see an effect twice, so they must recognize its ID.
    std::variant<Reply, Job> begin_confirm(const Effect& effect) {
        if (!stopped_.empty()) return Reply{Status::Unavailable, 0, false, {}, stopped_};
        Job out = job(Job::Kind::Confirm, effect.position);
        out.append.operation = effect.operation;
        return out;
    }
    Reply finish_confirm(const Outcome& outcome) {
        if (outcome.error == "STALE_EPOCH") return stop(Status::Stale, outcome.error);
        // It can be repeated, so an unknown outcome needs no other care.
        return {outcome.error.empty() ? Status::Committed : Status::Fault, 0, false, {}, outcome.error};
    }

    /// Saves the state, so that the next start reads no events. The actor also does
    /// this by itself every SNAPSHOT_EVERY events. None if there is nothing to save.
    std::optional<Job> save() const {
        if (!stopped_.empty() || version_ == saved_) return std::nullopt;
        Job out = job(Job::Kind::Save);
        out.append.expected = version_;
        out.append.snapshot = snapshot(state_, declared_, declared_digest_);
        if (out.append.snapshot->size() > MAX_ITEM) return std::nullopt;
        return out;
    }
    void saved(const Outcome& outcome) {
        if (outcome.error.empty()) saved_ = version_;
    }

    /// Lets the next owner start at once. Use nothing else after this. None if this is
    /// no owner. It also works after a start that failed.
    std::optional<Job> release() const {
        if (epoch_ == 0) return std::nullopt;
        return job(Job::Kind::Release);
    }

    /// Accepts no more commands.
    Reply stop(Status status, const std::string& code) {
        stopped_ = code;
        return {status, 0, false, {}, code};
    }

private:
    /// What the actor becomes once the command is stored.
    struct Candidate {
        Value state;
        std::vector<Effect> effects;
        bool declares = false, saves = false;
        /// Why nothing can be stored.
        std::string fault;
    };
    /// Replies. The third is a 2 and the reason.
    static inline const Bytes ACCEPTED{1}, OTHER_REFUSED{3};

    static const Program& check_version(const Program& program) {
        if (program.version != 2) fail("UNSUPPORTED_PROGRAM");
        return program;
    }

    Job job(Job::Kind kind, std::int64_t position = 0) const {
        Job out;
        out.kind = kind;
        out.stream = stream_;
        out.epoch = epoch_;
        out.position = position;
        return out;
    }

    /// Fills in everything to store.
    void decide(const Value& command, Append& append) {
        // Room for the longest list, which one actor needs only during this call.
        thread_local std::vector<Cell> produced;
        const auto room = [](const Type& type) {
            produced.assign(MAX_EVENTS * type.width() + 2, Cell{0, nullptr});
            return produced.data();
        };
        const auto listed = [](std::int64_t count) {
            if (count < 0 || static_cast<std::uint64_t>(count) > MAX_EVENTS) fail("INVALID_PROGRAM");
            return static_cast<std::size_t>(count);
        };
        std::int64_t count = 0;
        const int code = program_.decide(state_.cells.data(), command.cells.data(), room(event_type_), &count);
        append.reply = ACCEPTED;
        if (code == 3) {
            append.reply = {2};
            put_prefixed(append.reply, std::string_view(produced[1].number ? produced[1].text : "", static_cast<std::size_t>(produced[1].number)));
            count = 0;
        } else check(code);
        std::vector<Bytes> events;
        for (std::size_t i = 0; i < listed(count); ++i) events.push_back(event_type_.encode(produced.data() + i * event_type_.width()));

        std::uint32_t schema = declared_;
        if (!events.empty() && (declared_ == 0 || declared_digest_ != event_digest_)) {
            const std::string& text = event_type_.text();
            append.events.push_back({0, ++schema, Bytes(text.begin(), text.end())});
            candidate_.declares = true;
        }
        // Apply before storing: an event that overflows here would also overflow on
        // every replay, and the actor could never start again.
        for (const Bytes& bytes : events) {
            const Value event = event_type_.decode(bytes);
            candidate_.state = applied(candidate_.state.cells.empty() ? state_ : candidate_.state, event);
            const bool named = event_type_.is_enum();
            append.events.push_back({static_cast<std::uint32_t>(event.cells[0].number), schema, Bytes(bytes.begin() + (named ? 4 : 0), bytes.end())});
            if (!effect_type_) continue;
            check(program_.effects(candidate_.state.cells.data(), event.cells.data(), room(*effect_type_), &count));
            for (std::size_t i = 0; i < listed(count); ++i) {
                Effect effect;
                effect.operation = append.operation;
                effect.position = static_cast<std::int64_t>(append.outbox.size());
                effect.id = effect_id(stream_, effect.operation, effect.position);
                effect.type = effect_type_->text();
                effect.value = effect_type_->encode(produced.data() + i * effect_type_->width());
                Bytes payload;
                put_prefixed(payload, effect.type);
                payload.insert(payload.end(), effect.value.begin(), effect.value.end());
                append.outbox.push_back(std::move(payload));
                candidate_.effects.push_back(std::move(effect));
            }
        }
        if (!append.fits()) fail("TOO_LARGE");
        if (version_ + static_cast<std::int64_t>(append.events.size()) - saved_ < SNAPSHOT_EVERY || events.empty()) return;
        append.snapshot = snapshot(candidate_.state, schema, event_digest_);
        candidate_.saves = append.snapshot->size() <= MAX_ITEM;
        if (!candidate_.saves) append.snapshot.reset();
    }

    static void check(int code) {
        if (code == 1) fail("ArithmeticOverflowError");
        if (code != 0) fail("UNKNOWN_CASE");
    }

    Value applied(const Value& state, const Value& event) {
        check(program_.apply_event(state.cells.data(), event.cells.data(), next_.data()));
        // The result points into its inputs, so copy it out before they go away.
        return state_type_.decode(state_type_.encode(next_.data()));
    }

    /// Applies one stored event.
    void replay(const Event& event) {
        ++version_;
        ++replayed_;
        if (event.kind == 0) {
            if (event.schema != declared_ + 1) fail("CORRUPT_JOURNAL");
            const std::string text(event.payload.begin(), event.payload.end());
            // An enum can gain cases at the end, and an older program can come back.
            if (text != event_type_.text()) {
                const Type type(text);
                if (!event_type_.extends(type) && !type.extends(event_type_)) fail("EVENT_TYPE_CHANGED");
            }
            return declare(event.schema, sha256(text));
        }
        if (declared_ == 0 || event.schema != declared_) fail("CORRUPT_JOURNAL");
        Bytes bytes;
        if (event_type_.is_enum()) put32(bytes, event.kind);
        else if (event.kind != 1) fail("UNKNOWN_CASE");
        bytes.insert(bytes.end(), event.payload.begin(), event.payload.end());
        state_ = applied(state_, event_type_.decode(std::move(bytes)));
    }

    void declare(std::uint32_t number, const Digest& type) {
        declared_ = number;
        declared_digest_ = type;
    }

    /// The replay rules, the state type, the newest event type and the state.
    Bytes snapshot(const Value& state, std::uint32_t schema, const Digest& type) const {
        Bytes out = fit_;
        put32(out, schema);
        out.insert(out.end(), type.begin(), type.end());
        out.insert(out.end(), state.bytes.begin(), state.bytes.end());
        return out;
    }
    /// Uses a saved state if this program would compute the same one.
    bool restore(const std::optional<Snapshot>& found) {
        if (!found || found->schema != SNAPSHOT_SCHEMA || found->state.size() < 100 || !std::equal(fit_.begin(), fit_.end(), found->state.begin())) return false;
        const auto at = found->state.begin() + 64;
        Digest type;
        std::copy(at + 4, at + 36, type.begin());
        declare(static_cast<std::uint32_t>(at[0]) << 24 | static_cast<std::uint32_t>(at[1]) << 16 | static_cast<std::uint32_t>(at[2]) << 8 | at[3], type);
        state_ = state_type_.decode(Bytes(at + 36, found->state.end()));
        version_ = saved_ = found->version;
        return true;
    }

    const Program& program_;
    Bytes stream_;
    Type state_type_, command_type_, event_type_;
    std::optional<Type> effect_type_;
    Digest event_digest_;
    Bytes fit_;  // The replay rules and the digest of the state type.
    std::vector<Cell> next_;
    Job::Kind step_ = Job::Kind::Take;
    std::int64_t epoch_ = 0, head_ = 0, version_ = 0, saved_ = 0, replayed_ = 0;
    Value state_;
    /// The newest event type that is stored: its number, or 0, and its digest.
    std::uint32_t declared_ = 0;
    Digest declared_digest_{};
    Candidate candidate_;
    std::vector<Effect> published_;
    std::string stopped_;
};

/// Runs a Machine and its storage on the calling thread. Every call blocks. If the
/// storage is on other computers, call its renew() several times in each lease.
class Actor {
public:
    /// Becomes the only owner and recovers the state. Throws Error if that fails. Try
    /// again later after HELD.
    Actor(Storage& store, const Program& program, const std::string& key, Probe probe = {})
        : store_(store), probe_(std::move(probe)), machine_(program, store.tenant(), key) {
        try {
            for (std::optional<Job> job = machine_.open(); job;) job = machine_.recover(perform(store_, *job));
        } catch (const Error&) {
            release();
            throw;
        }
    }

    const Machine& machine() const { return machine_; }

    /// Retry with the same operation ID and the same command. The command is encoded.
    Reply submit(const std::string& operation, Bytes encoded) {
        auto step = machine_.begin(operation, std::move(encoded));
        if (auto* reply = std::get_if<Reply>(&step)) return std::move(*reply);
        return machine_.finish(perform(store_, std::get<Job>(step), probe_));
    }

    /// See Machine.
    std::vector<Effect> take_effects() { return machine_.take_effects(); }
    Reply confirm(const Effect& effect) {
        auto step = machine_.begin_confirm(effect);
        if (auto* reply = std::get_if<Reply>(&step)) return std::move(*reply);
        return machine_.finish_confirm(perform(store_, std::get<Job>(step)));
    }
    void save() {
        if (const auto job = machine_.save()) machine_.saved(perform(store_, *job));
    }
    void release() {
        if (const auto job = machine_.release()) perform(store_, *job);
    }

private:
    friend class Transaction;
    friend class Journals;
    friend class Calls;
    Storage& store_;
    Probe probe_;
    Machine machine_;
};
}  // namespace atto::event_sourced_v1
