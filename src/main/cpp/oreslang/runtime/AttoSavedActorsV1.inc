// The host of saved actors, included by NativeSourceRootV1.cpp in place of `main`.
// See AttoSavedActorsV1.h.
//
// Each shard has a lane: an actor of the runtime that is no key of its own. The
// host fills it with a key's state and one message, waits until everything that
// the message started has ended, and takes the new state. In between, only the
// actor's own scheduler lane touches it.
#include "AttoSavedActorReportV1.hpp"
#include "AttoSavedActorStoreV1.hpp"
#include "AttoSavedActorsV1.h"

#include <cinttypes>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/random.h>
#endif

static_assert(ATTO_SOURCE_ACTOR_UPGRADE && ORES_SOURCE_HAS_MAIL_ACTORS, "a host of saved actors can load versions");

namespace {
namespace saved = atto::saved_actor_v1;
thread_local std::string saved_error, saved_name;

/// One version of the table's actor type.
struct SavedCode {
    std::shared_ptr<MailImage> image;
    MailLease keep; // it stays loaded
    size_t type = 0;
    const OresSourceMailActorDescriptorV1 *descriptor = nullptr;
    const AttoSourceMailSchemaV1 *schema = nullptr;
    saved::State state;
    std::vector<saved::Mail::Kind> receives; // for each ordinal

    std::optional<uint64_t> ordinal(saved::Mail::Kind kind) const {
        const auto found = std::find(receives.begin(), receives.end(), kind);
        return found == receives.end() ? std::nullopt : std::optional<uint64_t>(found - receives.begin());
    }
};
using SavedCodeRef = std::shared_ptr<const SavedCode>;
/// As OresSourceMailActorDescriptorV1::state_kinds, except that a bool is an int.
std::vector<uint64_t> saved_kinds(const std::vector<saved::Field> &fields) {
    std::vector<uint64_t> kinds;
    for (const auto &field : fields) {
        for (const bool text : field.type->text_cells)
            kinds.push_back(text ? ORES_SOURCE_MAIL_STATE_TEXT : ORES_SOURCE_MAIL_STATE_INT);
        for (const auto &column : field.type->columns)
            kinds.push_back(column.type->kind == saved::Type::Kind::text ? ORES_SOURCE_MAIL_STATE_TEXT_ARRAY : ORES_SOURCE_MAIL_STATE_ARRAY);
    }
    return kinds;
}
SavedCodeRef saved_code(OresSourceRootContextV1 &context, const std::shared_ptr<MailImage> &image, const std::string &actor) {
    const auto type = context.mail_types.find(actor);
    const auto *descriptor = type == context.mail_types.end() ? nullptr : image->find(type->second);
    if (!descriptor)
        throw saved::Error("this version has no actor " + actor);
    const auto position = mail_position(*image, type->second);
    const auto &contract = image->contracts[position];
    if (!valid_contract(contract) || !image->schemas)
        throw saved::Error("actor " + actor + " has a type that cannot be compared between versions");
    if (descriptor->init_count)
        throw saved::Error("actor " + actor + " takes constructor arguments, which a saved actor cannot");
    if (descriptor->serial & ORES_SOURCE_MAIL_ACTOR_ISOLATED)
        throw saved::Error("an isolated actor cannot be a saved actor: " + actor);
    auto code = std::make_shared<SavedCode>();
    code->image = image;
    code->keep = MailLease(*image);
    code->type = type->second;
    code->descriptor = descriptor;
    code->schema = &image->schemas[position];
    code->state = saved::State::read(actor, {contract.state, contract.state_bytes});
    for (std::string_view rest(contract.messages, contract.message_bytes); !rest.empty();) {
        const auto one = rest.substr(0, rest.find(','));
        rest.remove_prefix(std::min(rest.size(), one.size() + 1));
        code->receives.push_back(one == "int" ? saved::Mail::Kind::number : one == "bool" ? saved::Mail::Kind::flag
                                 : one == "String" ? saved::Mail::Kind::text : saved::Mail::Kind::none);
        if (code->receives.back() == saved::Mail::Kind::none)
            throw saved::Error("actor " + actor + " receives a type other than int, bool and String, which cannot be saved");
    }
    auto kinds = std::vector<uint64_t>(descriptor->state_kinds, descriptor->state_kinds + descriptor->state_count);
    std::replace(kinds.begin(), kinds.end(), uint64_t{ORES_SOURCE_MAIL_STATE_BOOL}, uint64_t{ORES_SOURCE_MAIL_STATE_INT});
    if (kinds != saved_kinds(code->state.fields) || code->receives.size() != descriptor->message_count ||
        code->state.fields.size() != code->schema->field_count)
        throw saved::Error("the contract of actor " + actor + " does not fit its code");
    return code;
}

/// What a lane gets for one turn.
struct SavedTurn {
    SavedCodeRef code;
    std::unique_ptr<atto::runtime::ActorMemory> memory;
    std::unique_ptr<MailArrays> arrays;
    bool first = false; // make the key's first state
    std::unique_ptr<MailMove> move; // run a migration block first. Its `old` heap has the cells `before`
    std::vector<uint64_t> before;
    std::optional<MailMessage> message;
};
auto saved_is_text(const uint64_t *kinds) {
    return [kinds](size_t field) { return kinds[field] == ORES_SOURCE_MAIL_STATE_TEXT; };
}
void saved_make(SavedTurn &turn, const std::vector<uint64_t> &kinds) {
    turn.memory = atto::runtime::ActorMemory::create(kinds.size());
    const auto arrays = mail_array_kinds(kinds.data(), kinds.size());
    if (turn.memory && !arrays.empty())
        turn.arrays = MailArrays::open(arrays, *turn.memory);
    if (!turn.memory || (!arrays.empty() && !turn.arrays))
        throw saved::Error("no memory for the actor's heap");
}
void saved_fill(SavedTurn &turn, const std::vector<saved::Field> &fields, const std::vector<saved::Value> &values) {
    const auto kinds = saved_kinds(fields);
    saved_make(turn, kinds);
    bool fits = true;
    size_t at = 0, array = 0;
    for (size_t i = 0; i < fields.size(); ++i) {
        for (const auto &cell : values[i].cells) {
            if (kinds[at] == ORES_SOURCE_MAIL_STATE_TEXT)
                fits = fits && turn.memory->set_text(at, cell.text);
            else
                turn.memory->set_number(at, cell.number);
            ++at;
        }
        for (const auto &column : values[i].columns) {
            fits = fits && turn.arrays->load(array++, column.numbers, column.texts);
            ++at;
        }
    }
    if (!fits)
        throw saved::Error("the saved state does not fit in the actor's heap");
    turn.memory->commit(saved_is_text(kinds.data()));
}
std::vector<saved::Value> saved_values(const MailActor &mail, const std::vector<saved::Field> &fields) {
    std::vector<saved::Value> values(fields.size());
    size_t at = 0, array = 0;
    for (size_t i = 0; i < fields.size(); ++i) {
        for (const bool text : fields[i].type->text_cells) {
            auto &cell = values[i].cells.emplace_back();
            if (text)
                cell.text = mail.memory->text(at);
            else
                cell.number = mail.memory->number(at);
            ++at;
        }
        for (size_t column = 0; column < fields[i].type->columns.size(); ++column, ++at)
            if (fields[i].type->columns[column].type->kind == saved::Type::Kind::text)
                values[i].columns.emplace_back(mail.arrays->texts(array++));
            else
                values[i].columns.emplace_back(mail.arrays->elements(array++));
    }
    return values;
}

/// A new lane. Like mail_reserve, but the actor does not belong to a guest.
LocalActor &saved_lane(OresSourceRootContextV1 &context, const SavedCode &code) {
    LocalActor entry;
    entry.mail = std::make_shared<MailActor>();
    entry.mail->type = code.type;
    entry.mail->name.assign(code.descriptor->name_utf8, code.descriptor->name_bytes);
    entry.mail->lane = std::make_unique<MailLane>();
    entry.owner_task = -1;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    OresNativeActorRef parent{};
    if (context.next_actor_slot > max_actor_slots)
        throw saved::Error("the host has no room for this many shards");
    if (spawn_parent_locked(context, false, parent) != ORES_SOURCE_OP_OK ||
        !(entry.ref = spawn_registered_actor_locked(context, parent, false)).scheduler_domain)
        throw saved::Error("the runtime refuses another actor");
    entry.id = context.new_handle();
    auto &lane = context.add_actor(std::move(entry));
    context.mail_slots[lane.ref.actor_slot] = &lane;
    return lane;
}
/// The code of a lane that rests. Its lease on the code before ends.
void saved_lane_code(OresSourceRootContextV1 &context, LocalActor &actor, const SavedCode &code) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    actor.mail->route = actor.mail->code = {MailLease(*code.image), code.descriptor};
    actor.mail->move.reset();
}
/// Ends a turn that waits: nothing of it is kept. One that has ended stays as it is.
void saved_lane_cancel(OresSourceRootContextV1 &context, LocalActor &actor) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (!actor.mail->life.spawned())
        return;
    actor.mail->lane->cancelled = true;
    mail_kick_locked(context, actor);
}
struct SavedTakenBack {}; // thrown for a turn that was cancelled
void saved_lane_start(OresSourceRootContextV1 &context, LocalActor &actor, SavedTurn turn) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    auto &mail = *actor.mail;
    auto &lane = *mail.lane;
    require(!mail.life.spawned() && !mail.life.ended() && mail.frames.empty() && mail.inbox.empty());
    lane.failed = nullptr;
    lane.cancelled = false;
    lane.outputs.clear();
    lane.convert = turn.move != nullptr;
    mail.arrays.reset(); // before the heap they are in
    mail.memory = std::move(turn.memory);
    mail.arrays = std::move(turn.arrays);
    mail.route = mail.code = {MailLease(*turn.code->image), turn.code->descriptor};
    mail.move = std::move(turn.move);
    if (mail.move) {
        lane.before_kinds = std::move(turn.before);
        lane.before = *turn.code->descriptor;
        lane.before.state_kinds = lane.before_kinds.data();
        lane.before.state_count = lane.before_kinds.size();
        mail.code.descriptor = &lane.before;
    }
    mail.settled.clear();
    mail.start_counted = turn.first;
    context.mail_outstanding += turn.first;
    if (turn.message) {
        turn.message->sequence = mail.next_sequence++;
        mail.waiting_bytes += turn.message->bytes;
        ++mail.outstanding;
        ++context.mail_outstanding;
        mail.inbox.push_back(std::move(*turn.message));
    }
    mail.life.load(turn.first);
    mail_kick_locked(context, actor);
}
/// False if it has not ended by then. Without a time it waits for the end.
bool saved_lane_wait(OresSourceRootContextV1 &context, LocalActor &actor, std::optional<std::chrono::milliseconds> wait) {
    std::unique_lock<std::mutex> lock(context.mailbox_mutex);
    const auto rests = [&] { return !actor.mail->life.spawned(); };
    if (wait)
        return actor.mail->lane->rested.wait_for(lock, *wait, rests);
    actor.mail->lane->rested.wait(lock, rests);
    return true;
}
/// What a turn leaves: the state and the outputs of its message.
struct SavedTaken {
    saved::Bytes state;
    std::vector<MailOutput> outputs;
};
/// Of a turn that has ended. Throws if the turn failed.
SavedTaken saved_lane_take(OresSourceRootContextV1 &context, LocalActor &actor, const SavedCode &code) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    auto &mail = *actor.mail;
    const auto drop = [](MailActor *of) {
        of->arrays.reset();
        of->memory.reset();
    };
    const std::unique_ptr<MailActor, decltype(drop)> after(&mail, drop);
    if (mail.lane->failed == mail_taken_back)
        throw SavedTakenBack{};
    if (mail.lane->failed)
        throw saved::Error(mail.lane->failed);
    return {saved::encode(code.state.fields, saved_values(mail, code.state.fields)), std::move(mail.lane->outputs)};
}
} // namespace

namespace {
class SavedDeploy;
}
struct AttoSavedHostV1 {
    OresSourceRootContextV1 context;
    std::mutex mutex; // of the list of images and of `tables`
    std::vector<std::unique_ptr<AttoSavedTableV1>> tables;
    std::vector<std::unique_ptr<SavedDeploy>> deploys; // their endpoints are closed first
    explicit AttoSavedHostV1(ProcessOptions options);
    ~AttoSavedHostV1();
};
struct AttoSavedTableV1 {
    struct Evidence {
        uint64_t saved = 0, failed = 0; // messages, and the times that a key stopped or could not start
        uint64_t stopped = 0, converted = 0; // for the report: each time that a key stopped, and keys
    };

  private:
    struct Active { // a key that this table owns in the store
        int64_t epoch = 0;
        saved::Snapshot saved;
        std::deque<saved::Record> waiting;
        uint64_t used = 0; // the number of its last message, on its shard
        bool more = false; // in the file, after these. Only in a table that shares its shards
    };
    struct Stop {
        std::string reason;
        uint64_t version = 0;
        bool unread = false; // no loaded version could say what its saved state means
    };
    struct Shard {
        /// Whoever saves for a key of the shard has it, so that its messages have the same order in
        /// memory as in the file. Taken before `mutex_` and after `first_mutex_`, and free while
        /// the sink or a message runs.
        std::unique_ptr<std::mutex> saving = std::make_unique<std::mutex>();
        LocalActor *lane = nullptr;
        SavedCodeRef code;
        SavedCodeRef next;    // it changes to this one when it is no longer busy
        bool returns = false; // which is the one it had before
        uint64_t epoch = 1;
        uint64_t messages = 0;
        bool busy = false;    // one thread works for it, or its lane runs
        bool running = false; // the lane has a message, or has ended it
        std::string key;      // of that message
        std::deque<std::string> ready;
        std::set<std::string> queued; // the same keys
        std::map<std::string, Active> active;
        std::map<std::string, Stop> stopped;
        // For a table that shares its shards: this process's hold on the shard, by its epoch, and
        // the hold that the keys above belong to. They differ only while the shard is busy.
        std::optional<int64_t> claim, taken;

        void schedule(const std::string &key) {
            if (queued.insert(key).second)
                ready.push_back(key);
        }
        void unschedule(const std::string &key) {
            if (queued.erase(key))
                ready.erase(std::find(ready.begin(), ready.end(), key));
        }
        /// It is not busy.
        void take(std::optional<int64_t> hold) {
            ready.clear();
            queued.clear();
            active.clear();
            stopped.clear();
            claim = taken = hold;
        }
    };
    /// A shard's `saving` and the table's lock.
    struct Hold {
        std::unique_lock<std::mutex> saving, table;
        void lock() {
            saving.lock();
            table.lock();
        }
        void unlock() {
            table.unlock();
            saving.unlock();
        }
    };
    // Keys without work that a shard keeps in memory. Loading one again costs a write.
    static constexpr size_t idle_keys = 256;

    AttoSavedHostV1 &host_;
    const std::string tenant_, domain_, actor_, address_;
    const AttoSavedSinkV1 sink_;
    void *const sink_context_;
    std::mutex mutex_; // of everything below but the first lane
    saved::Store store_;
    std::map<uint64_t, SavedCodeRef> versions_; // by image
    std::map<uint64_t, Evidence> evidence_;      // the same
    struct Leaving {
        bool converting = false, converted = false;
        std::string after;
        uint64_t retry_at = 0;
    };
    std::map<uint64_t, Leaving> leaving_; // versions that no shard runs, until nothing needs them
    std::vector<Shard> shards_;
    std::mutex first_mutex_; // of `first_`. Taken before the other one
    LocalActor *first_ = nullptr; // makes the first state of keys
    // While it does, guarded by `mutex_`: for a key of which shard, and with which version.
    const Shard *starting_ = nullptr;
    SavedCodeRef starting_code_;
    const int64_t remember_ms_; // negative: for ever
    struct Forgetting { // one pass over the old messages, now and then
        int64_t next_ms = 0;
        std::optional<int64_t> after;
        int64_t last = 0;
    } forgetting_;
    bool removal_fails_ = false;
    saved::Saves saves_; // of messages, turns and deliveries
    struct Sharing { // with other processes. Times are from a clock that is never set
        std::string process;
        uint64_t lease_ns = 0;
        uint64_t until = 0; // the others leave us our shards
        uint64_t renew_at = 0, retry_at = 0;
        std::vector<uint32_t> surplus;
        bool too_few = false, gained = false;
        int64_t changes = -1, read = 0;
    };
    std::optional<Sharing> share_;

    saved::Address at(const std::string &key) const { return {tenant_, domain_, actor_, key}; }
    saved::ActorType type() const { return {tenant_, domain_, actor_}; }
    uint32_t number(const Shard &shard) const { return static_cast<uint32_t>(&shard - shards_.data()); }
    static int64_t clock_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    // Sharing.
    static Sharing sharing(const char *name, int64_t lease_ms) {
        Sharing share;
        uint64_t random[2];
        if (!*name || lease_ms < 0 || (lease_ms && lease_ms < 100) || lease_ms > 3'600'000)
            throw saved::Error("a process that shares has a name, and a lease of 100 ms to an hour");
        if (getentropy(random, sizeof random) != 0)
            throw saved::Error("no random number for the name of this process");
        // Another one each time, so that a restarted process does not take its predecessor for itself.
        char text[34];
        std::snprintf(text, sizeof text, "/%016" PRIx64 "%016" PRIx64, random[0], random[1]);
        share.process = std::string(name) + text;
        share.lease_ns = static_cast<uint64_t>(lease_ms ? lease_ms : 10'000) * 1'000'000;
        return share;
    }
    Hold hold(Shard &shard) { return {std::unique_lock<std::mutex>(*shard.saving), std::unique_lock<std::mutex>(mutex_)}; }
    /// Without the table's lock, so that other shards can save in the same transaction. `run` may run
    /// on another thread, and uses only the store and what nobody changes while the shard saves.
    void save(Hold &hold, const std::function<void()> &run, bool counts = true) {
        hold.table.unlock();
        const auto began = now_ns();
        try {
            store_.save(run);
        } catch (...) {
            hold.table.lock();
            if (counts)
                saves_.add(now_ns() - began, false);
            throw;
        }
        hold.table.lock();
        if (counts)
            saves_.add(now_ns() - began, true);
    }
    /// This process may run messages of the shard.
    bool here(const Shard &shard) const {
        return !share_ || (shard.taken && shard.claim == shard.taken && now_ns() < share_->until &&
                           std::find(share_->surplus.begin(), share_->surplus.end(), number(shard)) == share_->surplus.end());
    }
    /// Another process has the shard, so what failed here says nothing about the key.
    bool lost(Shard &shard) {
        if (!share_ || shard.claim != shard.taken)
            return share_.has_value();
        try {
            if (store_.holds(type(), share_->process, {number(shard), *shard.taken}))
                return false;
        } catch (const saved::Error &) { // the key stops, as in any other failure of the file
            return false;
        }
        shard.claim.reset();
        return true;
    }
    /// What the file says. A message that runs is abandoned if the shard is lost: nothing of it is saved here.
    void set_claim(Shard &shard, std::optional<int64_t> claim) {
        if (shard.claim == claim)
            return;
        shard.claim = claim;
        if (!shard.busy)
            take_claim(shard);
        else if (shard.running)
            saved_lane_cancel(host_.context, *shard.lane);
    }
    /// The shard is not busy.
    void take_claim(Shard &shard) {
        shard.take(shard.claim);
        share_->gained |= shard.claim.has_value();
    }
    /// These keys may have messages that this table does not know.
    void wake(const std::set<std::string> &keys) {
        for (const auto &key : keys) {
            auto &shard = shards_[shard_of(key)];
            if (!shard.taken || shard.stopped.count(key))
                continue;
            if (const auto found = shard.active.find(key); found != shard.active.end())
                found->second.more = true;
            if (!(shard.running && shard.key == key)) // that one looks again when it ends
                shard.schedule(key);
        }
    }
    void renew() {
        auto &share = *share_;
        for (bool again = true; again;) {
            std::vector<uint32_t> give;
            for (const auto i : share.surplus)
                if (!shards_[i].busy) { // or its message ends first. No new one starts
                    shards_[i].take(std::nullopt);
                    give.push_back(i);
                }
            const auto before = now_ns();
            if (!share.surplus.empty() && give.empty() && before < share.renew_at)
                return;
            saved::Store::Transaction renewing(store_);
            const auto shares = store_.share(type(), share.process, shards(), clock_ms(), static_cast<int64_t>(share.lease_ns / 1'000'000), give);
            renewing.commit();
            share.until = before + share.lease_ns;
            share.renew_at = before + share.lease_ns / 3;
            share.retry_at = before + share.lease_ns / 50;
            std::vector<std::optional<int64_t>> claims(shards_.size());
            for (const auto &one : shares.claims)
                claims[one.shard] = one.epoch;
            again = share.surplus.empty() && !shares.surplus.empty();
            share.surplus = shares.surplus;
            share.too_few = shares.too_few;
            for (size_t i = 0; i < shards_.size(); ++i)
                set_claim(shards_[i], claims[i]);
        }
    }

    // The canonical address of a key and its shard, as in VirtualActorAddressV1 of
    // atto-source.java and AttoVirtualActorAddressV1 of atto-source.net. They take
    // text in Unicode normal form C, which this runtime cannot check.
    static std::string part(std::string_view value, const char *what, size_t most) {
        if (value.empty() || value.size() > most || value.find_first_not_of(' ') == value.npos ||
            std::any_of(value.begin(), value.end(), [](char c) { return c < ' ' || c > '~'; }))
            throw saved::Error(std::string("a ") + what + " has 1 to " + std::to_string(most) + " ASCII characters, not all of them blank");
        static constexpr char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
        std::string out = ".";
        for (size_t i = 0; i < value.size(); i += 3) {
            const auto byte = [&](size_t k) { return i + k < value.size() ? static_cast<uint32_t>(value[i + k]) : 0u; };
            const uint32_t bits = byte(0) << 16 | byte(1) << 8 | byte(2);
            for (size_t k = 0; k <= std::min<size_t>(3, value.size() - i); ++k)
                out += digits[bits >> (18 - 6 * k) & 63];
        }
        return out;
    }

    /// The state that another version saved, or this one.
    SavedTurn load(const SavedCodeRef &to, const std::string &schema, const saved::Bytes &bytes) const {
        SavedTurn turn;
        turn.code = to;
        const auto &fields = to->state.fields;
        if (schema == to->state.schema) {
            saved_fill(turn, fields, saved::decode(fields, bytes));
            return turn;
        }
        std::vector<std::pair<std::string, std::string>> old;
        for (const auto &[id, version] : versions_)
            if (version->state.schema == schema && old.empty())
                for (const auto &field : version->state.fields)
                    old.emplace_back(field.name, field.type->name);
        if (old.empty()) {
            const auto description = store_.description(schema);
            if (!description)
                throw saved::Error("the file does not say what fields the saved state has");
            old = saved::described(actor_, *description);
        }
        const auto is = [](const saved::Field &field, const auto &pair) { return field.name == pair.first && field.type->name == pair.second; };
        const auto by_block = [&](const AttoSourceMailMigrationV1 &block, const SavedCode &owner, MailPlan plan,
                                  const std::vector<saved::Field> &before, const std::vector<saved::Value> &values) {
            saved_fill(turn, before, values);
            plan.hook = &block.hook;
            plan.owner = owner.image.get();
            turn.before = saved_kinds(before);
            turn.move = std::make_unique<MailMove>();
            turn.move->old = std::move(turn.memory);
            turn.move->old_arrays = std::move(turn.arrays);
            turn.move->plan = std::move(plan);
            turn.move->to = {MailLease(*to->image), to->descriptor};
            saved_make(turn, saved_kinds(fields));
        };
        for (uint64_t i = 0; i < to->schema->migration_count; ++i) {
            const auto &block = to->schema->migrations[i];
            if (block.reverse || block.field_count != old.size())
                continue;
            std::vector<saved::Field> before, stored;
            for (uint64_t j = 0; j < block.field_count; ++j)
                before.push_back(saved::read_field({block.fields[j].text, block.fields[j].text_bytes}));
            std::vector<size_t> places; // in `before`, of each stored field
            for (const auto &pair : old)
                for (size_t j = 0; j < before.size(); ++j)
                    if (is(before[j], pair)) {
                        stored.push_back(before[j]);
                        places.push_back(j);
                    }
            if (stored.size() != old.size())
                continue;
            auto values = saved::decode(stored, bytes);
            std::vector<saved::Value> ordered(values.size());
            for (size_t j = 0; j < values.size(); ++j)
                ordered[places[j]] = std::move(values[j]);
            MailPlan plan;
            plan.read = own_cells(saved_kinds(before).size());
            plan.write = own_cells(to->descriptor->state_count);
            by_block(block, *to, std::move(plan), before, ordered);
            return turn;
        }
        for (const auto &[id, from] : versions_)
            for (uint64_t i = 0; from->state.schema == schema && i < from->schema->migration_count; ++i) {
                MailPlan plan;
                if (const auto &block = from->schema->migrations[i]; block.reverse && same_fields(block, *to->schema, plan.write)) {
                    plan.read = own_cells(from->descriptor->state_count);
                    by_block(block, *from, std::move(plan), from->state.fields, saved::decode(from->state.fields, bytes));
                    return turn;
                }
            }
        std::vector<saved::Field> stored;
        std::vector<saved::Value> values(fields.size());
        std::vector<size_t> places;
        for (const auto &pair : old) {
            const auto found = std::find_if(fields.begin(), fields.end(), [&](const auto &field) { return is(field, pair); });
            if (found == fields.end())
                throw saved::Error("the saved field " + pair.first + " is gone or has another type, and no migration block says what becomes of it");
            stored.push_back(*found);
            places.push_back(static_cast<size_t>(found - fields.begin()));
        }
        auto decoded = saved::decode(stored, bytes);
        std::vector<bool> known(fields.size(), false);
        for (size_t i = 0; i < places.size(); ++i) {
            known[places[i]] = true;
            values[places[i]] = std::move(decoded[i]);
        }
        for (size_t i = 0; i < fields.size(); ++i) {
            const auto &made = to->schema->fields[i];
            if (known[i])
                continue;
            const bool array = !fields[i].type->columns.empty();
            if (array ? made.default_word != 1 : !made.has_default)
                throw saved::Error("the new field " + fields[i].name + " has no value to start from, and no migration block gives it a value");
            if (array) { // it starts without elements
                values[i].columns.resize(fields[i].type->columns.size());
                continue;
            }
            values[i].cells.resize(fields[i].type->text_cells.size());
            if (fields[i].type->text_cells.at(0))
                values[i].cells[0].text.assign(made.default_bytes ? made.default_text : "", made.default_bytes);
            else
                values[i].cells[0].number = made.default_word;
        }
        saved_fill(turn, fields, values);
        return turn;
    }
    static MailMessage message(const SavedCode &code, const saved::Mail &mail) {
        const auto ordinal = code.ordinal(mail.kind);
        if (!ordinal)
            throw saved::Error("this version does not receive a message of this type");
        MailMessage out;
        out.ordinal = *ordinal;
        out.type = code.image->message_type(code.type);
        out.payload.scalar = mail.number;
        out.payload.text = mail.text;
        out.bytes = mail_bytes(out.payload);
        return out;
    }

    bool reads(const SavedCodeRef &code, const saved::SavedStates &group) const {
        try {
            (void)load(code, group.schema, group.sample);
            return true;
        } catch (const saved::Error &) {
            return false;
        }
    }
    /// Before a version runs: can it take up what the file holds? No state is changed.
    /// States that the versions which run now cannot read either do not count.
    SavedCodeRef version(uint64_t id, bool opens_anyway = false) {
        if (const auto known = versions_.find(id); known != versions_.end())
            return known->second;
        std::shared_ptr<MailImage> image;
        SavedCodeRef code;
        {
            std::lock_guard<std::mutex> guard(host_.mutex);
            image = mail_image(host_.context, id);
            if (!image)
                throw saved::Error("no version " + std::to_string(id) + " is loaded");
            code = saved_code(host_.context, image, actor_);
        }
        for (const auto &group : store_.saved_states(tenant_, domain_, actor_))
            try {
                (void)load(code, group.schema, group.sample);
            } catch (const saved::Error &) {
                if (shards_.empty() ? !opens_anyway : std::any_of(shards_.begin(), shards_.end(), [&](const auto &shard) { return reads(shard.code, group); }))
                    throw;
            }
        for (const auto &group : store_.waiting_messages(tenant_, domain_, actor_))
            if (const auto mail = saved::decode_mail(group.greatest); !code->ordinal(mail.kind))
                throw saved::Error("messages wait that this version does not receive: " + std::to_string(group.messages));
        // While some shards run another version, a shard may have to go back to it.
        versions_.emplace(id, code);
        try {
            std::vector<saved::Value> zero(code->state.fields.size());
            for (size_t i = 0; i < zero.size(); ++i) {
                zero[i].cells.resize(code->state.fields[i].type->text_cells.size());
                zero[i].columns.resize(code->state.fields[i].type->columns.size());
            }
            const auto state = saved::encode(code->state.fields, zero);
            for (const auto &shard : shards_) {
                (void)load(shard.code, code->state.schema, state);
                if (shard.code->receives != code->receives)
                    throw saved::Error("the two receive different types of messages");
            }
        } catch (const std::exception &failure) {
            versions_.erase(id);
            throw saved::Error(std::string("the version that runs now could not take over from this one: ") + failure.what());
        }
        return code;
    }

    /// Removes receipts that are old enough. Never more than a few, as messages wait for it.
    void forget_receipts() {
        constexpr int64_t at_once = 256, most_between = 3'600'000;
        if (remember_ms_ < 0)
            return;
        const int64_t now = clock_ms();
        if (!forgetting_.after && now < forgetting_.next_ms && forgetting_.next_ms - now <= most_between) // or the clock was set back
            return;
        try {
            saved::Store::Transaction removing(store_);
            if (!forgetting_.after) {
                forgetting_.next_ms = now + std::min(most_between, remember_ms_ / 8);
                store_.note_time(now);
                forgetting_.last = store_.accepted_before(now - remember_ms_);
                forgetting_.after = 0;
            }
            forgetting_.after = store_.forget(tenant_, domain_, actor_, *forgetting_.after, forgetting_.last, at_once);
            removing.commit();
            removal_fails_ = false;
        } catch (const saved::Error &) { // no reason to refuse the message
            forgetting_.after.reset();
            removal_fails_ = true;
        }
    }
    AttoSavedStatusV1 stop(Shard &shard, const std::string &key, const std::string &reason, bool unread = false) {
        shard.active.erase(key);
        if (lost(shard))
            return ATTO_SAVED_NOT_OWNER;
        shard.stopped[key] = {reason, shard.code->image->id, unread};
        evidence_[shard.code->image->id].failed += !unread;
        ++evidence_[shard.code->image->id].stopped;
        saved_error = reason;
        return ATTO_SAVED_STOPPED;
    }
    static bool runs(const Shard &shard, const SavedCodeRef &code) { return shard.code == code || shard.next == code; }
    /// The shard is no longer busy.
    void release(Shard &shard) {
        shard.busy = false;
        if (shard.claim != shard.taken)
            take_claim(shard);
        if (!shard.next)
            return;
        const auto before = std::exchange(shard.code, std::exchange(shard.next, nullptr))->image->id;
        ++shard.epoch;
        saved_lane_code(host_.context, *shard.lane, *shard.code);
        if (shard.returns)
            again(shard, before);
    }
    /// Continues the keys that stopped on a version, or without one those whose state was not read.
    static uint64_t again(Shard &shard, std::optional<uint64_t> version) {
        uint64_t count = 0;
        for (auto stop = shard.stopped.begin(); stop != shard.stopped.end();) {
            if (version ? stop->second.version != *version : !stop->second.unread) {
                ++stop;
                continue;
            }
            shard.schedule(stop->first);
            stop = shard.stopped.erase(stop);
            ++count;
        }
        return count;
    }
    /// A table keeps every key that has work, and those of the others that ran last.
    static void settle(Shard &shard, const std::string &key) {
        const auto found = shard.active.find(key);
        if (found == shard.active.end())
            return;
        if (!found->second.waiting.empty() || found->second.more)
            shard.schedule(key);
        found->second.used = ++shard.messages;
        if (shard.active.size() <= idle_keys)
            return;
        size_t idle = 0;
        auto oldest = shard.active.end();
        for (auto one = shard.active.begin(); one != shard.active.end(); ++one) {
            if (!one->second.waiting.empty() || one->second.more)
                continue;
            ++idle;
            if (oldest == shard.active.end() || one->second.used < oldest->second.used)
                oldest = one;
        }
        if (idle > idle_keys)
            shard.active.erase(oldest);
    }
    /// Gives the sink outputs that are in the file. The shard is busy; the sink runs
    /// without the lock.
    void deliver(Hold &lock, const std::string &key, const Active &active, const std::vector<saved::Record> &outputs) {
        for (const auto &output : outputs) {
            const auto mail = saved::decode_mail(output.payload);
            if (mail.kind == saved::Mail::Kind::none)
                throw saved::Error("an output waits whose type is not supported here");
            const AttoSavedValueV1 value{mail.kind == saved::Mail::Kind::number ? ATTO_SAVED_INT
                                         : mail.kind == saved::Mail::Kind::flag ? ATTO_SAVED_BOOL : ATTO_SAVED_STRING,
                                         mail.number, mail.text.data(), mail.text.size()};
            lock.unlock();
            const bool delivered = sink_ && sink_(sink_context_, key.c_str(), output.id.c_str(), &value) == 0;
            lock.lock();
            if (!delivered)
                throw saved::Error("an output was not delivered: " + output.id);
            save(lock, [&] {
                store_.check_owner(at(key), active.epoch);
                store_.acknowledge(at(key), output.id);
            });
        }
    }
    /// Takes the key over in the store and sends what its last owner left unsent.
    /// The shard is busy; the sink runs without the lock.
    Active &activate(Hold &lock, Shard &shard, const std::string &key) {
        if (const auto found = shard.active.find(key); found != shard.active.end())
            return found->second;
        decltype(store_.activate(at(key))) taken;
        save(lock, [&] {
            if (share_ && !(shard.taken && store_.holds(type(), share_->process, {number(shard), *shard.taken})))
                throw saved::Error("another process has shard " + std::to_string(number(shard)));
            taken = store_.activate(at(key));
        }, false);
        auto &active = shard.active[key]; // at once, so that it gets the messages that the sink sends
        active.epoch = taken.epoch;
        active.saved = std::move(taken.saved);
        active.waiting.assign(std::make_move_iterator(taken.inbox.begin()), std::make_move_iterator(taken.inbox.end()));
        deliver(lock, key, active, taken.outbox);
        return active;
    }
    /// Returns the outputs, which are then in the file.
    std::vector<saved::Record> save(Hold &lock, Active &active, const SavedCode &code, const std::string &key, SavedTaken taken, bool with_message) {
        saved::Snapshot next{code.state.schema, active.saved.version + 1, std::move(taken.state)};
        std::vector<saved::Record> outputs;
        for (const auto &output : taken.outputs) {
            const auto kind = output.kind == ORES_SOURCE_MAIL_STATE_INT    ? saved::Mail::Kind::number
                              : output.kind == ORES_SOURCE_MAIL_STATE_BOOL ? saved::Mail::Kind::flag
                                                                           : saved::Mail::Kind::text;
            outputs.push_back({active.waiting.front().id + "/" + std::to_string(outputs.size()), saved::encode(saved::Mail{kind, output.number, output.text})});
        }
        save(lock, [&] {
            if (with_message)
                store_.check_turn(at(key), active.epoch, active.waiting.front().id, next.version, active.saved.schema);
            else
                store_.check_owner(at(key), active.epoch);
            if (next.schema != active.saved.schema)
                store_.describe(code.state);
            if (with_message)
                store_.save_turn(at(key), active.waiting.front().id, next, active.saved.schema, outputs);
            else
                store_.convert(at(key), next, active.saved.schema);
        }, with_message);
        evidence_[code.image->id].converted += next.schema != active.saved.schema;
        active.saved = std::move(next);
        if (with_message) {
            active.waiting.pop_front();
            ++evidence_[code.image->id].saved;
        }
        return outputs;
    }
    Shard &shard_at(uint32_t shard) {
        if (shard >= shards_.size())
            throw saved::Error("the table has no shard " + std::to_string(shard));
        return shards_[shard];
    }

  public:
    /// With `atto deploy`, keys that this version cannot read do not keep the others from
    /// running: a version that was tried may have saved them when the last process ended.
    AttoSavedTableV1(AttoSavedHostV1 &host, const AttoSavedTableOptionsV1 &options)
        : host_(host), tenant_(options.tenant), domain_(options.domain), actor_(options.actor),
          address_("atto-va1" + part(domain_, "domain", 128) + part(actor_, "actor type", 128)), sink_(options.sink),
          sink_context_(options.context), store_(options.file), remember_ms_(options.remember_ms ? options.remember_ms : int64_t{7} * 24 * 3'600'000) {
        if (options.share_as)
            share_ = sharing(options.share_as, options.lease_ms);
        (void)part(tenant_, "tenant", 128);
        if (!options.shards || options.shards >= max_actor_slots)
            throw saved::Error("a table has 1 to " + std::to_string(max_actor_slots - 1) + " shards");
        const auto code = version(options.version, options.deploy != nullptr);
        {
            saved::Store::Transaction describing(store_);
            store_.describe(code->state);
            describing.commit();
        }
        shards_.resize(options.shards);
        first_ = &saved_lane(host.context, *code);
        for (auto &shard : shards_) {
            shard.lane = &saved_lane(host.context, *code);
            shard.code = code;
        }
    }
    ~AttoSavedTableV1() {
        if (share_)
            try {
                saved::Store::Transaction leaving(store_);
                store_.leave(type(), share_->process);
                leaving.commit();
            } catch (const std::exception &) { // the others wait for the end of the lease, then
            }
    }
    /// What the version that all shards run cannot read.
    std::string warning() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string out;
        for (const auto &group : store_.saved_states(tenant_, domain_, actor_))
            try {
                (void)load(shards_[0].code, group.schema, group.sample);
            } catch (const saved::Error &failure) {
                out = std::to_string(group.actors) + " keys were saved by a version that is not loaded, and stop until it is staged again: " + failure.what();
            }
        return out;
    }
    AttoSavedStatusV1 share() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!share_)
            throw saved::Error("the table was opened without share_as");
        auto &share = *share_;
        const auto changes = store_.changes(); // before anything is read, so that nothing can be missed
        const bool changed = changes != share.changes;
        const auto now = now_ns();
        if (now >= share.renew_at || !share.surplus.empty() || (share.too_few && changed && now >= share.retry_at))
            renew();
        if (std::exchange(share.gained, false))
            try {
                wake(store_.unfinished(type()));
            } catch (const saved::Error &) {
                share.gained = true;
                throw;
            }
        if (changed) {
            wake(store_.arrived(type(), share.read));
            share.changes = changes;
        }
        return ATTO_SAVED_OK;
    }
    bool runs(uint32_t number) {
        std::lock_guard<std::mutex> lock(mutex_);
        return here(shard_at(number));
    }
    uint32_t shard_of(const std::string &key) const {
        uint64_t remainder = 0;
        for (const auto byte : atto::event_sourced_v1::sha256(address_ + part(key, "key", 256)))
            remainder = (remainder * 256 + byte) % shards_.size();
        return static_cast<uint32_t>(remainder);
    }
    AttoSavedStatusV1 tell(const std::string &key, const saved::Record &message, saved::Mail::Kind kind) {
        auto &shard = shards_[shard_of(key)];
        if (message.id.empty() || message.id.size() > 1024 || !saved::valid_utf8(message.id))
            throw saved::Error("a message ID has 1 to 1024 bytes of UTF-8");
        auto lock = hold(shard);
        if (!shard.code->ordinal(kind))
            throw saved::Error("actor " + actor_ + " does not receive a message of this type");
        SavedCodeRef code;
        std::optional<saved::Bytes> first;
        if (!shard.active.count(key) && !store_.exists(at(key))) {
            // Without the table's lock: on_start may take its time.
            lock.unlock();
            std::lock_guard<std::mutex> making(first_mutex_);
            lock.lock();
            while (!first && !store_.exists(at(key))) { // another thread may have been first
                code = shard.next ? shard.next : shard.code;
                SavedTurn turn;
                turn.code = code;
                turn.first = true;
                saved_make(turn, saved_kinds(code->state.fields));
                saved_lane_start(host_.context, *first_, std::move(turn));
                starting_ = &shard;
                starting_code_ = code;
                lock.unlock();
                (void)saved_lane_wait(host_.context, *first_, std::nullopt);
                lock.lock();
                starting_ = nullptr;
                starting_code_ = nullptr;
                try {
                    first = saved_lane_take(host_.context, *first_, *code).state;
                } catch (const SavedTakenBack &) { // the version before makes it
                } catch (const std::exception &) {
                    ++evidence_[code->image->id].failed;
                    throw;
                }
            }
        }
        bool fresh = false;
        save(lock, [&] {
            if (first) {
                store_.describe(code->state);
                (void)store_.bootstrap(at(key), code->state.schema, *first);
            }
            fresh = store_.enqueue(at(key), message);
        });
        if (share_) {
            wake({key}); // and read it from the file: another process's may come before it
            return fresh ? ATTO_SAVED_OK : ATTO_SAVED_DUPLICATE;
        }
        if (const auto found = shard.active.find(key); fresh && found != shard.active.end())
            found->second.waiting.push_back(message);
        if (!shard.stopped.count(key) && !(shard.running && shard.key == key)) // that one looks again when it ends
            shard.schedule(key);
        return fresh ? ATTO_SAVED_OK : ATTO_SAVED_DUPLICATE;
    }
    AttoSavedStatusV1 start(uint32_t number) {
        auto &shard = shard_at(number);
        auto lock = hold(shard);
        if (shard.busy)
            return ATTO_SAVED_BUSY;
        if (!here(shard))
            return ATTO_SAVED_NOT_OWNER;
        forget_receipts();
        while (!shard.ready.empty()) {
            const auto key = saved_name = shard.ready.front();
            shard.unschedule(key);
            shard.busy = true;
            bool loading = false;
            try {
                auto &active = activate(lock, shard, key);
                if (active.waiting.empty() && active.more) {
                    for (auto &message : store_.unread(at(key)))
                        active.waiting.push_back(std::move(message));
                    active.more = false;
                }
                // The sink may have taken its time, and `atto deploy` or another process has the shard now.
                if (active.waiting.empty() || shard.next || shard.claim != shard.taken) {
                    release(shard);
                    settle(shard, key);
                    continue;
                }
                const auto mail = saved::decode_mail(active.waiting.front().payload);
                loading = true;
                auto turn = load(shard.code, active.saved.schema, active.saved.state);
                loading = false;
                turn.message = message(*shard.code, mail);
                saved_lane_start(host_.context, *shard.lane, std::move(turn));
                shard.unschedule(key); // the sink may have sent it a message
                shard.running = true;
                shard.key = key;
                saved_name = key;
                return ATTO_SAVED_OK;
            } catch (const std::exception &failure) {
                shard.unschedule(key);
                const auto status = stop(shard, key, failure.what(), loading);
                release(shard);
                return status;
            }
        }
        return ATTO_SAVED_IDLE;
    }
    AttoSavedStatusV1 finish(uint32_t number, std::optional<std::chrono::milliseconds> wait) {
        auto &shard = shard_at(number);
        auto lock = hold(shard);
        if (!shard.running)
            return shard.busy ? ATTO_SAVED_BUSY : ATTO_SAVED_IDLE;
        lock.unlock();
        if (!saved_lane_wait(host_.context, *shard.lane, wait))
            return ATTO_SAVED_BUSY;
        lock.lock();
        if (!shard.running) // another thread has saved it
            return ATTO_SAVED_IDLE;
        shard.running = false;
        const auto key = saved_name = shard.key;
        try {
            auto &active = shard.active.at(key);
            auto left = saved_lane_take(host_.context, *shard.lane, *shard.code);
            if (shard.claim != shard.taken)
                throw SavedTakenBack{};
            deliver(lock, key, active, save(lock, active, *shard.code, key, std::move(left), true));
        } catch (const SavedTakenBack &) {
            if (shard.claim != shard.taken) {
                release(shard);
                return ATTO_SAVED_NOT_OWNER;
            }
            shard.schedule(key); // it runs again, on the version before
        } catch (const std::exception &failure) {
            shard.unschedule(key); // the sink may have sent it a message
            saved_name = key;
            // A commit that failed may have happened. Only a new activation can tell.
            const auto status = stop(shard, key, failure.what());
            release(shard);
            return status;
        }
        release(shard);
        settle(shard, key);
        saved_name = key; // the sink may have used the table
        return ATTO_SAVED_OK;
    }
    AttoSavedStatusV1 status(const std::string &key) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto &stopped = shards_[shard_of(key)].stopped;
        const auto found = stopped.find(key);
        if (found == stopped.end())
            return ATTO_SAVED_OK;
        saved_error = found->second.reason;
        return ATTO_SAVED_STOPPED;
    }
    /// The first stopped key after this one.
    std::optional<std::string> next_stopped(const std::string &after) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::pair<const std::string, Stop> *first = nullptr;
        for (const auto &shard : shards_)
            if (const auto found = shard.stopped.upper_bound(after); found != shard.stopped.end() && (!first || found->first < first->first))
                first = &*found;
        if (!first)
            return std::nullopt;
        saved_error = first->second.reason;
        return first->first;
    }
    saved::Report report() {
        std::lock_guard<std::mutex> lock(mutex_);
        saved::Report report;
        report.actor = actor_;
        for (const auto &shard : shards_) {
            report.shards += !share_ || shard.taken;
            report.active += shard.active.size();
            report.stopped += shard.stopped.size();
        }
        std::tie(report.waiting_messages, report.waiting_outputs) = store_.backlog(type());
        for (const auto &[version, code] : versions_) {
            const auto &did = evidence_[version];
            report.nodes[std::to_string(version)] = {did.saved, did.stopped, did.converted};
        }
        report.saves = saves_;
        report.removal_fails = removal_fails_;
        return report;
    }
    AttoSavedStatusV1 resume(const std::string &key, bool discard) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto &shard = shards_[shard_of(key)];
        if (!here(shard))
            return ATTO_SAVED_NOT_OWNER;
        const bool stopped = shard.stopped.count(key) != 0;
        if (!stopped && !store_.exists(at(key)))
            return ATTO_SAVED_OK;
        if (stopped && discard) {
            saved::Store::Transaction dropping(store_);
            const auto taken = store_.activate(at(key));
            if (!taken.inbox.empty()) {
                const auto version = taken.saved.version + 1;
                store_.check_turn(at(key), taken.epoch, taken.inbox.front().id, version, taken.saved.schema);
                store_.save_turn(at(key), taken.inbox.front().id, {taken.saved.schema, version, taken.saved.state}, taken.saved.schema, {});
            }
            dropping.commit();
        }
        shard.stopped.erase(key);
        if (!(shard.running && shard.key == key))
            shard.schedule(key);
        return ATTO_SAVED_OK;
    }
    uint64_t retry(uint64_t version) {
        std::lock_guard<std::mutex> lock(mutex_);
        uint64_t count = 0;
        for (auto &shard : shards_)
            count += again(shard, version);
        return count;
    }
    AttoSavedStatusV1 move(uint32_t number, uint64_t version, uint64_t &epoch) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto &shard = shard_at(number);
        if (epoch != shard.epoch)
            return ATTO_SAVED_STALE_EPOCH;
        if (shard.code->image->id == version)
            return ATTO_SAVED_OK;
        if (shard.busy)
            return ATTO_SAVED_BUSY;
        shard.next = this->version(version);
        shard.returns = false;
        release(shard);
        epoch = shard.epoch;
        return ATTO_SAVED_OK;
    }
    AttoSavedStatusV1 convert(const std::string &after, uint32_t limit, std::optional<std::string> &last, uint32_t &converted, uint32_t &failed) {
        std::unique_lock<std::mutex> table(mutex_);
        const auto code = shards_[0].code;
        if (std::any_of(shards_.begin(), shards_.end(), [&](const auto &shard) { return shard.code != code; }))
            throw saved::Error("the shards run different versions");
        const auto keys = store_.saved_by_others(tenant_, domain_, actor_, code->state.schema, after, limit);
        table.unlock();
        for (const auto &key : keys) {
            auto &shard = shards_[shard_of(key)];
            auto lock = hold(shard);
            // One that has work is converted by it.
            if (shard.busy || shard.code != code || shard.queued.count(key) || !here(shard))
                continue;
            if (shard.stopped.count(key)) {
                ++failed;
                continue;
            }
            shard.busy = true;
            bool loading = false;
            try {
                auto &active = activate(lock, shard, key);
                if (active.saved.schema != code->state.schema) {
                    loading = true;
                    auto turn = load(code, active.saved.schema, active.saved.state);
                    loading = false;
                    saved_lane_start(host_.context, *shard.lane, std::move(turn));
                    lock.unlock();
                    (void)saved_lane_wait(host_.context, *shard.lane, std::nullopt); // a block never waits
                    lock.lock();
                    (void)save(lock, active, *code, key, saved_lane_take(host_.context, *shard.lane, *code), false);
                    ++converted;
                }
                release(shard);
                settle(shard, key);
            } catch (const std::exception &failure) {
                shard.unschedule(key);
                failed += stop(shard, key, failure.what(), loading) == ATTO_SAVED_STOPPED;
                release(shard);
            }
        }
        last = keys.size() < limit ? std::nullopt : std::optional(keys.back());
        return ATTO_SAVED_OK;
    }

    // What `atto deploy` does to the table. Only its endpoint's thread calls these.

    uint32_t shards() const { return static_cast<uint32_t>(shards_.size()); }
    /// Throws if this version would stop on what the file holds, or could not be taken back.
    void admit(uint64_t id) {
        std::lock_guard<std::mutex> lock(mutex_);
        // It may be known from a deploy before. The file has changed since.
        if (const auto known = versions_.find(id);
            known != versions_.end() && std::none_of(shards_.begin(), shards_.end(), [&](const auto &shard) { return runs(shard, known->second); }))
            versions_.erase(known);
        (void)version(id);
        leaving_.erase(id);
        for (auto &shard : shards_) // it may be the one that saved them
            (void)again(shard, std::nullopt);
    }
    /// The first `share` shards run `candidate` and the others `stable`. A shard
    /// that runs a message changes when that has ended. One that goes back does not
    /// wait for it: the message runs again. Returns how many have not changed yet.
    size_t route(uint32_t share, uint64_t candidate, uint64_t stable) {
        std::lock_guard<std::mutex> lock(mutex_);
        size_t left = 0;
        for (uint32_t i = 0; i < shards_.size(); ++i) {
            auto &shard = shards_[i];
            const auto &wanted = versions_.at(i < share ? candidate : stable);
            shard.next = shard.code == wanted ? nullptr : wanted;
            shard.returns = i >= share;
            if (shard.returns && starting_ == &shard && starting_code_ != wanted)
                saved_lane_cancel(host_.context, *first_);
            if (!shard.next)
                continue;
            if (!shard.busy) {
                release(shard);
                continue;
            }
            ++left;
            if (shard.returns && shard.running)
                saved_lane_cancel(host_.context, *shard.lane);
        }
        return left;
    }
    size_t misplaced(uint32_t share, uint64_t candidate, uint64_t stable) {
        std::lock_guard<std::mutex> lock(mutex_);
        size_t count = 0;
        for (uint32_t i = 0; i < shards_.size(); ++i)
            count += shards_[i].code->image->id != (i < share ? candidate : stable);
        return count;
    }
    AttoDeployHealthReportV1 health(uint32_t share, uint64_t candidate, uint64_t stable) {
        std::lock_guard<std::mutex> lock(mutex_);
        AttoDeployHealthReportV1 out{};
        for (uint32_t i = 0; i < shards_.size(); ++i) {
            const bool chosen = i < share;
            const bool faulty = !shards_[i].stopped.empty() || shards_[i].code->image->id != (chosen ? candidate : stable);
            ++(chosen ? out.candidate_members : out.stable_members);
            (chosen ? out.candidate_unhealthy : out.stable_unhealthy) += faulty;
        }
        return out;
    }
    Evidence evidence(uint64_t id) {
        std::lock_guard<std::mutex> lock(mutex_);
        return evidence_[id];
    }
    /// True once nothing needs this version any more. While keys that it saved can
    /// only go on through its `downgrade to` block, a few are converted per call.
    bool forget(uint64_t id) {
        constexpr uint32_t at_once = 8;
        constexpr uint64_t pause_ns = 30'000'000'000;
        std::unique_lock<std::mutex> first(first_mutex_, std::try_to_lock);
        std::unique_lock<std::mutex> lock(mutex_);
        const auto found = versions_.find(id);
        if (found == versions_.end())
            return true;
        if (!first || std::any_of(shards_.begin(), shards_.end(), [&](const auto &shard) { return runs(shard, found->second); }))
            return false;
        auto &leaving = leaving_[id];
        if (now_ns() < leaving.retry_at)
            return false;
        const auto code = shards_[0].code;
        if (leaving.converting) {
            if (std::any_of(shards_.begin(), shards_.end(), [&](const auto &shard) { return shard.code != code; }))
                return false; // converting waits for the end of a later deploy
            first.unlock();
            lock.unlock();
            std::optional<std::string> last;
            uint32_t converted = 0, failed = 0;
            (void)convert(leaving.after, at_once, last, converted, failed);
            leaving.after = last.value_or("");
            leaving.converting = last.has_value();
            leaving.converted = !leaving.converting;
            return false;
        }
        const auto states = store_.saved_states(tenant_, domain_, actor_);
        const auto readable = [&] {
            std::vector<bool> out;
            for (const auto &shard : shards_)
                for (const auto &group : states)
                    out.push_back(reads(shard.code, group));
            return out;
        };
        const auto before = readable();
        auto kept = versions_.extract(found);
        if (readable() != before) {
            versions_.insert(std::move(kept));
            // Some were busy, or cannot be converted.
            if (leaving.converted)
                leaving.retry_at = now_ns() + pause_ns;
            leaving.converting = !leaving.converted;
            leaving.converted = false;
            return false;
        }
        saved_lane_code(host_.context, *first_, *code);
        leaving_.erase(id);
        return true;
    }
};

namespace {
#include "AttoSavedActorDeployV1.inc"
template <typename Call> AttoSavedStatusV1 saved_call(Call call) {
    saved_error.clear();
    try {
        return call();
    } catch (const std::exception &failure) {
        saved_error = failure.what();
        return ATTO_SAVED_ERROR;
    }
}
void saved_require(bool valid) {
    if (!valid)
        throw saved::Error("invalid argument");
}
saved::Mail saved_mail(const AttoSavedValueV1 *value) {
    saved_require(value && value->kind >= ATTO_SAVED_INT && value->kind <= ATTO_SAVED_STRING);
    saved::Mail mail;
    if (value->kind == ATTO_SAVED_STRING) {
        saved_require(value->text || !value->text_bytes);
        mail.kind = saved::Mail::Kind::text;
        mail.text.assign(value->text ? value->text : "", value->text_bytes);
    } else {
        mail.kind = value->kind == ATTO_SAVED_INT ? saved::Mail::Kind::number : saved::Mail::Kind::flag;
        mail.number = value->kind == ATTO_SAVED_INT ? value->number : value->number != 0;
    }
    return mail;
}
// As `retire` does for a program whose main has returned. What a receive cleans up
// has its usual time.
void saved_close(OresSourceRootContextV1 &context) {
    const auto stop = [&] {
        for (auto &[id, actor] : context.actors)
            if (!actor.stopped)
                mail_force_locked(context, actor);
    };
    const auto deadline = now_ns() + cleanup_deadline_ns;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        context.retiring = true;
        stop();
    }
    for (;;) {
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            if (std::all_of(context.actors.begin(), context.actors.end(), [](const auto &item) { return item.second.stopped; }))
                break;
            if (now_ns() >= deadline && !context.cleanup_over.exchange(true))
                stop();
        }
        std::unique_lock<std::mutex> lock(context.finish_mutex);
        context.finished.wait_for(lock, std::chrono::milliseconds(10));
    }
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
    close_files(context);
#endif
    close_vm(context);
}
} // namespace

AttoSavedHostV1::AttoSavedHostV1(ProcessOptions options) : context(std::move(options)) {}
AttoSavedHostV1::~AttoSavedHostV1() = default;
const char *atto_saved_error(void) { return saved_error.c_str(); }
AttoSavedStatusV1 atto_saved_open(int count, const char *const *list, AttoSavedHostV1 **out) {
    return saved_call([&] {
        saved_require(out && count >= 0 && (list || !count));
        std::vector<std::string> copies{"saved-actors"};
        copies.insert(copies.end(), list, list + count);
        std::vector<char *> arguments;
        for (auto &copy : copies)
            arguments.push_back(copy.data());
        auto parsed = options(static_cast<int>(arguments.size()), arguments.data());
        if (parsed.actor_control >= 0 || !parsed.actor_deploy_socket.empty() || !parsed.actor_deploy_service.empty())
            throw saved::Error("a table of saved actors takes the endpoint for `atto deploy` in its options");
        auto host = std::make_unique<AttoSavedHostV1>(std::move(parsed));
        auto &context = host->context;
        context.stdio = {-1, 1, 2};
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
        open_files(context);
#endif
#if defined(ATTO_SOURCE_ENV) && ATTO_SOURCE_ENV
        open_environment(context.config.env);
#endif
        require(load_descriptors(context) && load_pipe_descriptors(context) && load_mail_descriptors(context));
        open_vm(context);
        *out = host.release();
        return ATTO_SAVED_OK;
    });
}
AttoSavedStatusV1 atto_saved_load(AttoSavedHostV1 *host, const char *path, const char *sha256, uint64_t *version) {
    return saved_call([&] {
        saved_require(host && path && sha256 && version);
        std::lock_guard<std::mutex> guard(host->mutex);
        switch (upgrade_load(host->context, path, sha256, *version)) {
        case ATTO_UPGRADE_OK:
            return ATTO_SAVED_OK;
        case ATTO_UPGRADE_RESOURCE_LIMIT:
            throw saved::Error("too many versions are loaded");
        default:
            throw saved::Error("this file is not a version that the host can load, or has another SHA-256");
        }
    });
}
void atto_saved_close(AttoSavedHostV1 *host) {
    if (!host)
        return;
    saved_close(host->context);
    delete host;
}
AttoSavedStatusV1 atto_saved_table_open(AttoSavedHostV1 *host, const AttoSavedTableOptionsV1 *options, AttoSavedTableV1 **out) {
    return saved_call([&] {
        saved_require(host && options && out && options->file && options->tenant && options->domain && options->actor);
        const auto keep = [&](std::unique_ptr<AttoSavedTableV1> table) {
            std::lock_guard<std::mutex> guard(host->mutex);
            return host->tables.emplace_back(std::move(table)).get();
        };
        if (!options->deploy) {
            *out = keep(std::make_unique<AttoSavedTableV1>(*host, *options));
            return ATTO_SAVED_OK;
        }
        SavedDeploy *deploy = nullptr; // outlives the endpoint, which may keep it from here on
        {
            auto made = std::make_unique<SavedDeploy>(*host, options->actor);
            std::lock_guard<std::mutex> guard(host->mutex);
            deploy = host->deploys.emplace_back(std::move(made)).get();
            if (const auto &program = *host->context.mail_images.front(); code_known(program))
                atto_deploy_control_main_code_v1(options->deploy, program.code->main);
        }
        const char *const name = options->deploy_name ? options->deploy_name : options->actor;
        AttoActorImageV1 *image = nullptr;
        const auto restored = atto_deploy_control_restore_target_v1(options->deploy, name, options->actor, &SavedDeploy::operations, deploy, &image);
        std::string passed_over = restored == ATTO_DEPLOY_OK || restored == ATTO_DEPLOY_INVALID_ARGUMENT ? "" // no store
                                                                                                         : "the stored version is not usable";
        auto chosen = *options;
        std::unique_ptr<AttoSavedTableV1> table;
        if (image) {
            chosen.version = SavedDeploy::id(image);
            try {
                table = std::make_unique<AttoSavedTableV1>(*host, chosen);
            } catch (const std::exception &failure) {
                passed_over = std::string("the stored version cannot continue: ") + failure.what();
                chosen.version = options->version;
            }
        }
        if (!table)
            table = std::make_unique<AttoSavedTableV1>(*host, chosen);
        *out = keep(std::move(table));
        deploy->serve(**out, chosen.version);
        if (atto_deploy_control_add_target_v1(options->deploy, name, options->actor, &SavedDeploy::operations, deploy) != ATTO_DEPLOY_OK)
            throw saved::Error(std::string("`atto deploy` does not take this table: the name ") + name + " is used already, or not one of letters, digits, dots, _ and -");
        if (atto_deploy_control_take_back_v1(options->deploy, name) != ATTO_DEPLOY_OK)
            passed_over += std::string(passed_over.empty() ? "" : "; ") + "a version that was being tried is not usable";
        if (const auto warning = (*out)->warning(); !warning.empty())
            passed_over += (passed_over.empty() ? "" : "; ") + warning;
        saved_error = passed_over;
        return ATTO_SAVED_OK;
    });
}
AttoSavedStatusV1 atto_saved_tell(AttoSavedTableV1 *table, const char *key, const char *message_id, const AttoSavedValueV1 *value) {
    return saved_call([&] {
        saved_require(table && key && message_id);
        const auto mail = saved_mail(value);
        return table->tell(key, {message_id, saved::encode(mail)}, mail.kind);
    });
}
int atto_saved_shard(AttoSavedTableV1 *table, const char *key, uint32_t *shard) {
    return saved_call([&] {
        saved_require(table && key && shard);
        *shard = table->shard_of(key);
        return ATTO_SAVED_OK;
    });
}
AttoSavedStatusV1 atto_saved_share(AttoSavedTableV1 *table) {
    return saved_call([&] {
        saved_require(table);
        return table->share();
    });
}
int atto_saved_runs(AttoSavedTableV1 *table, uint32_t shard) {
    bool here = false;
    (void)saved_call([&] {
        saved_require(table);
        here = table->runs(shard);
        return ATTO_SAVED_OK;
    });
    return here;
}
AttoSavedStatusV1 atto_saved_start(AttoSavedTableV1 *table, uint32_t shard) {
    return saved_call([&] {
        saved_require(table);
        return table->start(shard);
    });
}
AttoSavedStatusV1 atto_saved_finish(AttoSavedTableV1 *table, uint32_t shard, int64_t wait_ms, const char **key) {
    return saved_call([&] {
        saved_require(table);
        // A condition variable adds the wait to the clock: a week is as good as longer.
        const auto wait = std::chrono::milliseconds(std::min<int64_t>(wait_ms, 604800000));
        const auto status = table->finish(shard, wait_ms < 0 ? std::nullopt : std::optional(wait));
        if (key)
            *key = status == ATTO_SAVED_OK || status == ATTO_SAVED_STOPPED ? saved_name.c_str() : nullptr;
        return status;
    });
}
AttoSavedStatusV1 atto_saved_dispatch(AttoSavedTableV1 *table, uint32_t shard, const char **key) {
    const auto started = atto_saved_start(table, shard);
    if (key)
        *key = started == ATTO_SAVED_STOPPED ? saved_name.c_str() : nullptr;
    return started == ATTO_SAVED_OK ? atto_saved_finish(table, shard, -1, key) : started;
}
AttoSavedStatusV1 atto_saved_key(AttoSavedTableV1 *table, const char *key) {
    return saved_call([&] {
        saved_require(table && key);
        return table->status(key);
    });
}
AttoSavedStatusV1 atto_saved_next_stopped(AttoSavedTableV1 *table, const char *after, const char **key) {
    return saved_call([&] {
        saved_require(table && key);
        const auto next = table->next_stopped(after ? after : "");
        *key = next ? (saved_name = *next).c_str() : nullptr;
        return next ? ATTO_SAVED_STOPPED : ATTO_SAVED_OK;
    });
}
AttoSavedStatusV1 atto_saved_metrics(AttoSavedTableV1 *table, const char **text) {
    return saved_call([&] {
        saved_require(table && text);
        saved_name = saved::open_metrics(table->report());
        *text = saved_name.c_str();
        return ATTO_SAVED_OK;
    });
}
AttoSavedStatusV1 atto_saved_resume(AttoSavedTableV1 *table, const char *key, int discard) {
    return saved_call([&] {
        saved_require(table && key);
        return table->resume(key, discard != 0);
    });
}
uint64_t atto_saved_retry(AttoSavedTableV1 *table, uint64_t version) { return table ? table->retry(version) : 0; }
AttoSavedStatusV1 atto_saved_move(AttoSavedTableV1 *table, uint32_t shard, uint64_t version, uint64_t *epoch) {
    return saved_call([&] {
        saved_require(table && epoch);
        return table->move(shard, version, *epoch);
    });
}
AttoSavedStatusV1 atto_saved_convert(AttoSavedTableV1 *table, const char *after, uint32_t limit, const char **last,
                                     uint32_t *converted, uint32_t *stopped) {
    return saved_call([&] {
        saved_require(table && limit && last && converted && stopped);
        *converted = *stopped = 0;
        std::optional<std::string> end;
        const auto status = table->convert(after ? after : "", limit, end, *converted, *stopped);
        *last = end ? (saved_name = *end).c_str() : nullptr;
        return status;
    });
}
