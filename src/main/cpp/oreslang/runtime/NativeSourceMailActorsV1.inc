// General actors, included by NativeSourceRootV1.cpp.
//
// Everything below "lane state" is touched only by code running on the
// actor's scheduler lane. The mailbox fields are guarded by mailbox_mutex.
// One coalesced DATA kick asks the lane to look at its mailbox; resumptions
// arrive as generation-fenced wakes and never run another actor's frame.
void wipe(void *data, size_t bytes) {
    if (!bytes)
        return;
    std::memset(data, 0, bytes);
    __asm__ __volatile__("" : : "r"(data) : "memory");
}
void wipe(ores::source_transfer::FrozenValue &value) {
    wipe(value.text.data(), value.text.size());
    value.text.clear();
    value.scalar = 0;
    for (auto &child : value.children)
        wipe(child);
}
#include "AttoSourceMailTypesV1.inc"
// Arrays of one incarnation. `live` is what the source reads and writes.
// `saved` holds the committed elements of the arrays that this turn changed.
// Both are in the actor's own heap, like the arrays of its turns, so elements
// can change hands. They have to be gone before that heap is.
class MailArrays {
    class Copy {
        OresNativeIntArrayRegion *region_ = nullptr;
        std::vector<OresNativeIntArrayHandle> tokens_;

      public:
        Copy() = default;
        Copy(const Copy &) = delete;
        Copy &operator=(const Copy &) = delete;
        ~Copy() {
            for (const auto token : tokens_)
                oreslang_int_array_drop(region_, token);
            if (region_)
                oreslang_int_array_region_close(region_);
        }
        bool open(size_t count, const AttoRegionMemoryV1 *memory) {
            if (oreslang_int_array_try_region_open_cli_in(&region_, memory) != ORES_NATIVE_ARRAY_OK)
                return false;
            tokens_.reserve(count);
            for (size_t i = 0; i < count; ++i)
                if (!add())
                    return false;
            return true;
        }
        bool add() {
            OresNativeIntArrayHandle token = 0;
            if (oreslang_int_array_try_new(region_, &token) != ORES_NATIVE_ARRAY_OK)
                return false;
            tokens_.push_back(token);
            return true;
        }
        OresNativeIntArrayRegion *region() const { return region_; }
        const std::vector<OresNativeIntArrayHandle> &tokens() const { return tokens_; }
        // Releases the storage of one array. Its free slot serves the new one.
        void clear(size_t at) {
            oreslang_int_array_drop(region_, tokens_[at]);
            require(oreslang_int_array_try_new(region_, &tokens_[at]) == ORES_NATIVE_ARRAY_OK);
        }
        bool exchange(size_t at, OresNativeIntArrayRegion *region, OresNativeIntArrayHandle token) {
            return oreslang_int_array_try_exchange(region_, tokens_[at], region, token) == ORES_NATIVE_ARRAY_OK;
        }
        bool copy(size_t at, const Copy &from) {
            return oreslang_int_array_try_copy_from(from.region_, from.tokens_[at], region_, tokens_[at]) ==
                   ORES_NATIVE_ARRAY_OK;
        }
    };
    Copy live_, saved_;
    std::unique_ptr<Copy> stored_; // replaces what a restarted initializer writes
    std::vector<bool> changed_;

    // Runs `keep`, and once more without the storage of earlier turns.
    template <typename Keep> bool save(size_t at, Keep keep) {
        if (changed_[at])
            return true;
        if (!keep()) {
            for (size_t i = 0; i < size(); ++i)
                if (!changed_[i])
                    saved_.clear(i);
            if (!keep())
                return false;
        }
        changed_[at] = true;
        return true;
    }

  public:
    static std::unique_ptr<MailArrays> open(size_t count, const AttoRegionMemoryV1 *memory) {
        auto arrays = std::make_unique<MailArrays>();
        arrays->changed_.assign(count, false);
        return arrays->live_.open(count, memory) && arrays->saved_.open(count, memory) ? std::move(arrays) : nullptr;
    }
    size_t size() const { return changed_.size(); }
    void attach(int64_t *region, int64_t *tokens) const {
        *region = static_cast<int64_t>(reinterpret_cast<uintptr_t>(live_.region()));
        for (size_t i = 0; i < size(); ++i)
            tokens[i] = static_cast<int64_t>(live_.tokens()[i]);
    }
    bool touch(size_t at) {
        return save(at, [&] { return saved_.copy(at, live_); });
    }
    // The old elements move to `saved`, or back to the hook that ends soon.
    bool assign(size_t at, OresNativeIntArrayRegion *region, OresNativeIntArrayHandle token) {
        return region != live_.region() &&
               save(at, [&] { return saved_.exchange(at, live_.region(), live_.tokens()[at]); }) &&
               live_.exchange(at, region, token);
    }
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    bool changed(size_t at) const { return changed_[at]; }
    // The elements as one number, without those of an unfinished turn.
    int64_t digest(size_t at, bool committed) const {
        const Copy &copy = committed && changed_[at] ? saved_ : live_;
        std::vector<int64_t> elements(oreslang_int_array_length(copy.region(), copy.tokens()[at]));
        for (size_t i = 0; i < elements.size(); ++i)
            elements[i] = oreslang_int_array_get(copy.region(), copy.tokens()[at], i);
        return elements.empty() ? 0 : static_cast<int64_t>(atto_schedule_digest(elements.data(), elements.size() * sizeof(int64_t)));
    }
#endif
    void commit() { changed_.assign(size(), false); }
    void rollback() {
        for (size_t i = 0; i < size(); ++i)
            if (changed_[i])
                require(live_.exchange(i, saved_.region(), saved_.tokens()[i]));
        commit();
    }
    // The next incarnation's arrays, in its heap: the committed elements, both as
    // the current and as the stored state. Null when there is no room.
    std::unique_ptr<MailArrays> restart(const AttoRegionMemoryV1 *memory) {
        rollback();
        auto next = open(size(), memory);
        if (!next)
            return nullptr;
        next->stored_ = std::make_unique<Copy>();
        if (!next->stored_->open(size(), memory))
            return nullptr;
        for (size_t i = 0; i < size(); ++i)
            if (!next->live_.copy(i, live_) || !next->stored_->copy(i, live_))
                return nullptr;
        return next;
    }
    void keep_writes() { stored_.reset(); }
    void restore() {
        if (stored_)
            for (size_t i = 0; i < size(); ++i)
                require(live_.exchange(i, stored_->region(), stored_->tokens()[i]));
        stored_.reset();
    }
};
// One compiled guest: the program itself, or an actor image loaded later.
// Everything but the lease count is fixed before other threads see it.
// What the receives of one actor type came to on one image. A failed start or
// tear_down hook and a refused change of code count as failures as well.
struct MailEvidence {
    uint64_t completed = 0, failed = 0;
};
struct MailImage {
    uint64_t id = 0;
    void *library = nullptr; // the program itself has none
    std::string sha256;
    std::vector<const OresSourceMailActorDescriptorV1 *> descriptors;
    const AttoSourceMailContractV1 *contracts = nullptr; // only in a program that takes upgrades
    const AttoSourceMailSchemaV1 *schemas = nullptr;     // missing from an image built before migrations existed
    std::vector<size_t> types; // the process-wide number of each descriptor's actor name
    std::vector<const OresSourceMailActorDescriptorV1 *> by_type;
    std::vector<const MailType *> messages_by_type; // empty in a program that takes no upgrades
    mutable std::atomic<size_t> leases{0};
    mutable std::vector<MailEvidence> evidence; // by type; guarded by mailbox_mutex
    const OresSourceMailActorDescriptorV1 *find(size_t type) const {
        return type < by_type.size() ? by_type[type] : nullptr;
    }
    const MailType *message_type(size_t type) const {
        return type < messages_by_type.size() ? messages_by_type[type] : nullptr;
    }
};
MailEvidence &mail_evidence_locked(const MailImage &image, size_t type) {
    if (image.evidence.size() <= type)
        image.evidence.resize(type + 1);
    return image.evidence[type];
}
// Keeps an image loaded. An actor holds one for the code it is on, one for
// the code it was told to use, and one for each frame. Text literals point
// into the image, so a frame gives up its lease after its regions.
class MailLease {
    const MailImage *image_ = nullptr;

  public:
    MailLease() = default;
    explicit MailLease(const MailImage &image) : image_(&image) { image.leases.fetch_add(1, std::memory_order_relaxed); }
    MailLease(const MailLease &other) : image_(other.image_) {
        if (image_)
            image_->leases.fetch_add(1, std::memory_order_relaxed);
    }
    MailLease(MailLease &&other) noexcept : image_(std::exchange(other.image_, nullptr)) {}
    MailLease &operator=(MailLease other) noexcept {
        std::swap(image_, other.image_);
        return *this;
    }
    ~MailLease() {
        if (image_)
            image_->leases.fetch_sub(1, std::memory_order_release);
    }
    const MailImage *get() const { return image_; }
};
struct MailCode {
    MailLease image;
    const OresSourceMailActorDescriptorV1 *descriptor = nullptr;
    const MailType *message_type(size_t type) const { return image.get()->message_type(type); }
};
// Which code the actors of one type run while an operator rolls it out.
struct MailRollout {
    std::shared_ptr<MailImage> stable, candidate;
    MailLease keep_stable, keep_candidate;
    uint64_t salt = 0, generation = 0;
    uint32_t share = 0;    // of 10000
    uint64_t argument = 0; // see rollout_key_locked
};
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
// Text state appears in a schedule trace as a digest.
inline int64_t mail_digest(bool text, int64_t number, std::string_view view) {
    if (text)
        return view.empty() ? 0 : static_cast<int64_t>(atto_schedule_digest(view.data(), view.size()));
    return number;
}
#endif
enum class MailRole { start, receive, tear_down, migrate };
struct MailFrame {
    MailLease image; // first, so that it is released last
    std::unique_ptr<OresSourceTaskContextV1> task;
    MailRole role = MailRole::receive;
};
// How one version's state cells become another's.
struct MailPlan {
    bool same = false;                              // nothing to do
    const OresSourceMailCallbacksV1 *hook = nullptr; // a migration block; otherwise cells are copied
    const MailImage *owner = nullptr;               // the image that the block belongs to
    std::vector<size_t> read, write;                // field i of the block, or of the copy, is this cell
    std::vector<std::pair<size_t, const AttoSourceMailFieldV1 *>> defaults;
};
// A migration that is running. The actor's `memory` is already the new heap.
struct MailMove {
    MailCode to;
    uint64_t generation = 0;
    MailPlan plan;
    std::unique_ptr<atto::runtime::ActorMemory> old;
};
constexpr size_t mail_capacity = 512, mail_live_receives = 64, mail_restarts = 3;
constexpr uint64_t mail_restart_window_ns = 10000000000ull;
struct MailActor {
    std::string name;
    size_t type = 0;
    // Guarded by mailbox_mutex.
    MailCode route; // the code its next turn starts with
    uint64_t generation = 1, adopted = 1; // changes of route, and the last one the lane took up
    uint64_t previous = 0;                // the image a rollback returns to
    uint64_t failed = 0;                  // the last generation whose migration failed
    uint64_t faults = 0;                  // failed receives and hooks of the routed code since the route last changed
    uint64_t drain_deadline = 0;
    uint64_t key = 0, key_argument = 0; // the key made from that constructor argument; 0: none yet
    size_t unread = 0;              // accepted messages that the route cannot read; the code handles them first
    bool moving = false;            // the route has other state fields than the code: once unread is 0, no new receive starts
    std::unique_ptr<MailMove> move; // set and cleared by the lane, which alone uses what is in it
    std::deque<MailMessage> inbox;
    std::vector<OresNativeWakeTicket> waiters;
    uint64_t next_sequence = 0;
    size_t outstanding = 0; // accepted messages whose receive has not settled
    size_t reserved = 0;    // accepted messages of senders that have not committed
    bool spawned = false, dropped = false; // a reserved slot until spawned
    bool start_counted = false, stopping = false, forced = false, ended = false, kicked = false;
    // Lane state.
    MailCode code; // what new frames run; follows route between turns
    std::unique_ptr<atto::runtime::ActorMemory> memory; // this incarnation's state and frames
    std::unique_ptr<MailArrays> arrays;                 // none without an array in state
    std::map<int64_t, MailFrame> frames;
    std::deque<std::pair<int64_t, OresNativeWakeOutcome>> held;
    std::deque<uint64_t> failures;
    size_t receives = 0, tickets = 0;
    int64_t exclusive = 0; // the start or tear_down hook runs alone
    int64_t holder = 0;    // waits for output the source did not await
    bool started = false, restarted = false;
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    MailEvents events;
#endif
};
// Records what `actor` did, or with null what code outside general actors did.
// The caller is on the actor's lane, or holds mailbox_mutex for null.
void mail_event([[maybe_unused]] OresSourceRootContextV1 &context, [[maybe_unused]] LocalActor *actor,
                [[maybe_unused]] MailEventKind kind, [[maybe_unused]] int64_t peer = 0,
                [[maybe_unused]] uint64_t value = 0) noexcept {
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    if (context.config.actor_events < 0)
        return;
    const bool own = actor && actor->mail;
    const auto *image = own ? actor->mail->code.image.get() : context.mail_program;
    (own ? actor->mail->events : context.mail_events).add(context.mail_event_sequence, image ? image->id : 0, kind, peer, value);
#endif
}
void mail_kick_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    if (mail.kicked || actor.stopped)
        return;
    mail.kicked = ores_native_actor_scheduler_try_send(context.scheduler, actor.ref, 0) == ORES_NATIVE_SEND_ACCEPTED;
    require(mail.kicked);
}
void mail_force_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    actor.mail->forced = actor.mail->stopping = true;
    if (!actor.mail->ended)
        mail_kick_locked(context, actor);
}
// Ends a slot that was never spawned; its queued mail is refused.
void mail_drop_slot_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    if (actor.mail->spawned || actor.mail->dropped)
        return;
    --context.mail_unspawned;
    actor.mail->dropped = true;
    mail_force_locked(context, actor);
}
// The slots a finished or failed frame, or main (0), still holds.
void mail_drop_slots_locked(OresSourceRootContextV1 &context, int64_t owner) {
    for (auto &[id, actor] : context.actors)
        if (actor.mail && actor.owner_task == owner)
            mail_drop_slot_locked(context, actor);
}
void mail_stop_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    if (actor.mail->stopping)
        return;
    actor.mail->stopping = true;
    mail_kick_locked(context, actor);
}
void mail_wait_locked(LocalActor &actor, OresNativeWakeTicket ticket) {
    actor.mail->waiters.push_back(ticket);
}
// Waiters for ready and for done share one list. Each rechecks its own
// condition, and a retired waiter's ticket is refused by its generation.
void mail_notify_locked(OresSourceRootContextV1 &context, MailActor &mail) {
    for (auto &ticket : mail.waiters)
        (void)ores_native_actor_scheduler_publish_wake(context.scheduler, ticket, ORES_NATIVE_WAKE_READY);
    mail.waiters.clear();
}
void *mail_storage(LocalActor &actor, size_t bytes, size_t alignment, uint32_t &block) {
    return actor.mail->memory->allocate_frame(bytes, alignment, block);
}
const AttoRegionMemoryV1 *task_memory(const OresSourceTaskContextV1 &task) {
    return task.home ? task.home->mail->memory->regions() : nullptr;
}
// Which cells of the actor's current heap are text.
auto mail_is_text(const MailActor &mail) {
    return [kinds = (mail.move ? mail.move->to : mail.code).descriptor->state_kinds](size_t field) { return kinds[field] == ORES_SOURCE_MAIL_STATE_TEXT; };
}
// After main returns: first every accepted message finishes, then actors stop
// one at a time, newest first, so a child always ends before its creator.
bool mail_drained_locked(OresSourceRootContextV1 &context) {
    mail_drop_slots_locked(context, 0);
    if (context.mail_outstanding)
        return false;
    for (auto found = context.actors.rbegin(); found != context.actors.rend(); ++found) {
        auto &actor = found->second;
        if (!actor.mail || actor.stopped)
            continue;
        mail_stop_locked(context, actor);
        return false;
    }
    return true;
}
bool mail_actors_running(OresSourceRootContextV1 &context) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    return std::any_of(context.actors.begin(), context.actors.end(),
                       [](const auto &entry) { return entry.second.mail && !entry.second.stopped; });
}
void mail_settle_locked(OresSourceRootContextV1 &context, size_t count) {
    require(context.mail_outstanding >= count);
    context.mail_outstanding -= count;
    if (!context.mail_outstanding)
        publish_waiter(context, context.drain_waiter);
}
void mail_report(const OresSourceRootContextV1 &context, const LocalActor &actor, std::string_view event) {
    const std::string text = "actor " + actor.mail->name + " " + std::string(event) + "\n";
    if (context.stdio[2] >= 0)
        (void)!::write(context.stdio[2], text.data(), text.size());
}
// Until the switch, a new message must suit the old code and the new, so that
// the actor can still go either way. What only the new code reads is refused as
// FULL: the sender may try again.
bool mail_readable_now_locked(const MailActor &mail, const MailMessage &message) {
    return mail_readable(message, mail.code.message_type(mail.type)) &&
           (!mail.move || mail_readable(message, mail.move->to.message_type(mail.type)));
}
void mail_publish(OresSourceRootContextV1 &context, LocalActor &sender) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    for (auto &[target, message] : sender.outbox) {
        if (target->mail->ended) {
            wipe(message.payload);
            continue;
        }
        --target->mail->reserved;
        ATTO_SCHEDULE_RECORD("P %lld %llu", (long long)target->id, (unsigned long long)message.sequence);
        mail_event(context, &sender, MailEventKind::send, target->id, message.sequence);
        target->mail->inbox.push_back(std::move(message));
        mail_kick_locked(context, *target);
    }
    sender.outbox.clear();
}
void mail_discard(OresSourceRootContextV1 &context, LocalActor &sender) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    for (auto &[target, message] : sender.outbox) {
        ATTO_SCHEDULE_RECORD("X %lld %llu", (long long)target->id, (unsigned long long)message.sequence);
        if (target->mail->ended) {
            wipe(message.payload);
            continue;
        }
        --target->mail->reserved;
        --target->mail->outstanding;
        if (target->mail->unread && !mail_readable(message, target->mail->route.message_type(target->mail->type))) {
            --target->mail->unread;
            mail_kick_locked(context, *target);
        }
        wipe(message.payload);
        mail_settle_locked(context, 1);
        if (target->mail->stopping)
            mail_kick_locked(context, *target);
    }
    sender.outbox.clear();
}
// State is written to a private copy, and sends wait in the outbox. An
// explicit suspension or a completed receive commits both; a failed turn
// restores the last committed values and its messages are never delivered.
void mail_commit(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    mail_publish(context, actor);
    mail.memory->commit(mail_is_text(mail));
    if (mail.arrays)
        mail.arrays->commit();
}
bool mail_captures(MailActor &mail, OresSourceTaskContextV1 &task, MailRole role, MailMessage &message,
                   const std::vector<ores::source_transfer::FrozenValue> &init) {
    const auto &descriptor = *mail.code.descriptor;
    const auto add = [&](const OresSourceValueLayoutV2 &layout, const ores::source_transfer::FrozenValue &value) {
        TaskCapture capture;
        if (!ores::source_transfer::thaw(layout, &task.access, value, capture.value))
            return false;
        task.captures.push_back(std::move(capture));
        return true;
    };
    if (role == MailRole::start) {
        for (uint64_t i = 0; i < descriptor.init_count; ++i)
            if (!add(descriptor.init_shapes[i], init[i]))
                return false;
    } else if (role == MailRole::receive) {
        if (!add(descriptor.messages[message.ordinal], message.payload))
            return false;
        for (const auto value : {message.sequence, message.ordinal}) {
            TaskCapture capture;
            capture.value = static_cast<int64_t>(value);
            task.captures.push_back(std::move(capture));
        }
    }
    return true;
}
// The frame's regions are attached and active_task names it.
void mail_drop_frame(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &task) {
    if (task.retire && task.guest_prepared)
        task.retire(&task);
    if (task.scratch) {
        (void)ores_record_region_scratch_end();
        (void)ores_string_region_scratch_end();
        task.scratch = false;
    }
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        if (context.mail_unspawned)
            mail_drop_slots_locked(context, task.id);
    }
    if (task.pending.kind == PendingKind::write) {
        std::lock_guard<std::recursive_mutex> guard(context.output_mutex);
        const auto owner = context.output_owners.find(task.pending.fd);
        if (owner != context.output_owners.end() && owner->second == task.id)
            context.output_owners.erase(owner);
    }
    require(ores_record_region_root_detach(task.records));
    require(ores_record_region_root_drop(task.records));
    task.records = nullptr;
    (void)ores_string_region_end();
    atto_int_array_region_memory(nullptr);
    task.bytes.clear();
    if (task.storage)
        task.home->mail->memory->release_frame(task.storage_block);
    task.storage = nullptr;
    task.storage_block = 0;
}
void mail_forget_frame(MailActor &mail, int64_t id) {
    const auto found = mail.frames.find(id);
    if (found->second.role == MailRole::receive)
        --mail.receives;
    else
        mail.exclusive = 0;
    if (mail.holder == id)
        mail.holder = 0;
    mail.frames.erase(found);
}
// A suspended frame that will never resume. Its armed wake is cancelled and
// still delivered once; the lane then finds no frame for it.
void mail_abandon_frame(OresSourceRootContextV1 &context, MailActor &mail, int64_t id) {
    auto &task = *mail.frames.at(id).task;
    require(!active && !active_actor && !active_task);
    if (task.ticket.slot_generation)
        (void)ores_native_actor_scheduler_publish_wake(context.scheduler, task.ticket, ORES_NATIVE_WAKE_CANCELLED);
    task.ticket = {};
    active_task = &task;
    {
        ores::source_bytes::Scope byte_scope(task.bytes);
        task_attach(task, false);
        mail_drop_frame(context, task);
    }
    active_task = nullptr;
    mail_forget_frame(mail, id);
}
size_t mail_abandon_all(OresSourceRootContextV1 &context, MailActor &mail) {
    const auto receives = mail.receives;
    while (!mail.frames.empty())
        mail_abandon_frame(context, mail, mail.frames.begin()->first);
    mail.held.clear();
    return receives;
}
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
// Arrays are written in place, so what a turn did to them is recorded at its
// end. Reads of an array are not seen here.
void mail_trace_arrays(const MailActor &mail, int64_t frame) {
    const auto &descriptor = *mail.code.descriptor;
    for (size_t i = 0, at = 0; mail.arrays && i < descriptor.state_count; ++i) {
        if (descriptor.state_kinds[i] != ORES_SOURCE_MAIL_STATE_ARRAY)
            continue;
        if (mail.arrays->changed(at))
            atto_schedule_record("W %lld %zu %lld", (long long)frame, i, (long long)mail.arrays->digest(at, false));
        ++at;
    }
}
#endif
void mail_end(OresSourceRootContextV1 &context, LocalActor &actor, bool failed) {
    auto &mail = *actor.mail;
    (void)mail_abandon_all(context, mail);
    mail_discard(context, actor);
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    for (size_t i = 0, arrays = 0; mail.memory && i < mail.memory->fields(); ++i) {
        if (mail.code.descriptor->state_kinds[i] == ORES_SOURCE_MAIL_STATE_ARRAY) {
            if (mail.arrays)
                ATTO_SCHEDULE_RECORD("Z %lld %zu %lld", (long long)actor.id, i, (long long)mail.arrays->digest(arrays++, true));
            continue;
        }
        const bool text = mail_is_text(mail)(i);
        ATTO_SCHEDULE_RECORD("Z %lld %zu %lld", (long long)actor.id, i,
                             (long long)mail_digest(text, mail.memory->committed_number(i), text ? mail.memory->committed_text(i) : std::string_view{}));
    }
#endif
    ATTO_SCHEDULE_RECORD("L 1 %lld", (long long)actor.id);
    mail.arrays.reset();
    mail.memory.reset();
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (!mail.dropped) // a slot that was never spawned did nothing
        mail_event(context, &actor, mail.forced && !failed ? MailEventKind::cancel : MailEventKind::stop);
    mail.ended = mail.stopping = true;
    mail.route = mail.code = {};
    mail.moving = false;
    mail.unread = 0;
    for (auto &message : mail.inbox)
        wipe(message.payload);
    mail.inbox.clear();
    mail.reserved = 0;
    for (auto &value : actor.init_values)
        wipe(value);
    actor.init_values.clear();
    if (!actor.init_completed) {
        actor.init_completed = true;
        actor.init_error = Failure{failed ? EIO : ECANCELED, "actor " + mail.name + (failed ? " failed to start" : " stopped before it was ready")};
    }
    actor.termination_failed = failed;
    if (failed) {
        context.mail_failed = true;
        mark_worker_panic_locked(actor, 0);
    } else if (mail.forced && actor.under_workers)
        actor.terminal_kind = ORES_NATIVE_CONTROL_CANCELLED;
    mail_notify_locked(context, mail);
    mail_settle_locked(context, std::exchange(mail.outstanding, 0) + std::exchange(mail.start_counted, false));
}
void mail_started(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    mail.memory->take_stored(mail_is_text(mail));
    if (mail.arrays)
        mail.arrays->restore();
    mail_commit(context, actor);
    mail.started = true;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    actor.init_completed = actor.initialized = true;
    ATTO_SCHEDULE_RECORD("L 0 %lld", (long long)actor.id);
    mail_notify_locked(context, mail);
    mail.start_counted = false;
    mail_settle_locked(context, 1);
}
// The failed message and every suspended receive of this incarnation are
// abandoned. Messages that never started wait for the next incarnation, which
// takes over the last committed state and then runs its start hook again.
void mail_failed(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    mail_discard(context, actor);
    const auto now = now_ns();
    while (!mail.failures.empty() && now - mail.failures.front() > mail_restart_window_ns)
        mail.failures.pop_front();
    mail.failures.push_back(now);
    // Without memory for another incarnation the actor ends as well.
    auto memory = mail.failures.size() > mail_restarts ? nullptr : mail.memory->restart(mail_is_text(mail));
    std::unique_ptr<MailArrays> arrays;
    if (memory && mail.arrays && !(arrays = mail.arrays->restart(memory->regions())))
        memory.reset();
    if (!memory) {
        mail_report(context, actor, "ended after a failure");
        mail_end(context, actor, true);
        return;
    }
    mail_report(context, actor, "restarted after a failure");
    const auto abandoned = 1 + mail_abandon_all(context, mail);
    mail.arrays = std::move(arrays); // the old ones are in the old heap
    mail.memory = std::move(memory);
    mail.started = false;
    mail.restarted = true;
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    ++mail.events.incarnation;
#endif
    mail_event(context, &actor, MailEventKind::restart);
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    mail.start_counted = true;
    ++context.mail_outstanding;
    mail.outstanding -= abandoned;
    mail_settle_locked(context, abandoned);
}
#include "AttoSourceActorMigrationV1.inc"
void mail_arm(OresSourceRootContextV1 &context, LocalActor &actor, OresSourceTaskContextV1 &task) {
    require(task.generation != UINT64_MAX);
    OresNativeWakeTicket ticket{};
    const auto generation = ++task.generation;
    require(ores_native_actor_scheduler_reserve_wake(context.scheduler, actor.ref, actor.ref,
                static_cast<uint64_t>(task.id) + 2, generation, 1, generation, &ticket));
    require(ores_native_actor_scheduler_transfer_wake(context.scheduler, ticket));
    ++actor.mail->tickets;
    task.ticket = ticket;
    arm_readiness(context, task.pending, ticket);
}
void mail_run(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id, bool resume, MailMessage *message) {
    auto &mail = *actor.mail;
    auto &frame = mail.frames.at(id);
    auto &task = *frame.task;
    const auto role = frame.role;
    if (mail.holder == id)
        mail.holder = 0;
    require(!active && !active_actor && !active_task);
    active_task = &task;
    int64_t status = ORES_SOURCE_ROOT_FAILED, value = 0;
    bool parked = false;
    {
        ores::source_bytes::Scope byte_scope(task.bytes);
        task_attach(task, !task.started);
        task.started = true;
        try {
            if (resume)
                status = task.resume(&task, task.pending.pc, &value);
            else {
                task.guest_prepared = task.prepare_v2(&task, &task.access) == ORES_SOURCE_OP_OK;
                if (task.guest_prepared && mail_captures(mail, task, role, *message, actor.init_values))
                    status = task.init(&task, &value);
            }
        } catch (const std::exception &) {
            status = ORES_SOURCE_ROOT_FAILED;
        }
        parked = status == ORES_SOURCE_ROOT_SUSPENDED && task.pending.kind != PendingKind::none && !task.pending.completed &&
            ores_string_region_own_spans(); // no room left in the actor heap: the turn fails
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
        if (role != MailRole::migrate)
            mail_trace_arrays(mail, id);
#endif
        if (parked) {
            ATTO_SCHEDULE_RECORD("K %lld %d %lld", (long long)id, static_cast<int>(task.pending.kind),
                                 schedule_object(task.pending));
            task_detach(task);
        } else {
            if (task.pending.kind != PendingKind::none)
                status = ORES_SOURCE_ROOT_FAILED;
            ATTO_SCHEDULE_RECORD("E %lld %d", (long long)id, status == ORES_SOURCE_ROOT_COMPLETED);
            mail_drop_frame(context, task);
        }
    }
    active_task = nullptr;
    if (role == MailRole::migrate) {
        // A block has nothing to wait for; one that does is not from this compiler.
        if (parked)
            mail_abandon_frame(context, mail, id);
        else
            mail_forget_frame(mail, id);
        mail_moved(context, actor, !parked && status == ORES_SOURCE_ROOT_COMPLETED);
        return;
    }
    if (parked) {
        // Implicit output is not a suspension the source wrote: it keeps the
        // turn, so no other message interleaves and nothing is committed.
        if (task.pending.kind == PendingKind::write)
            mail.holder = id;
        else
            mail_commit(context, actor);
        mail_arm(context, actor, task);
        return;
    }
    const auto ran = std::move(frame.image); // keeps the image loaded until its result is counted
    mail_forget_frame(mail, id);
    if (status != ORES_SOURCE_ROOT_COMPLETED) {
        mail_event(context, &actor, MailEventKind::panic_notice);
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            ++mail_evidence_locked(*ran.get(), mail.type).failed;
            mail.faults += ran.get() == mail.route.image.get();
        }
        if (role == MailRole::receive)
            mail_failed(context, actor);
        else {
            mail_report(context, actor, role == MailRole::start ? "failed to start" : "failed in tear_down");
            mail_end(context, actor, true);
        }
        return;
    }
    if (role == MailRole::start)
        mail_started(context, actor);
    else if (role == MailRole::tear_down) {
        mail_publish(context, actor);
        mail_end(context, actor, false);
    } else {
        mail_commit(context, actor);
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        ++mail_evidence_locked(*ran.get(), mail.type).completed;
        --mail.outstanding;
        mail_settle_locked(context, 1);
    }
}
void mail_begin(OresSourceRootContextV1 &context, LocalActor &actor, MailRole role, MailMessage message = {}) {
    auto &mail = *actor.mail;
    const auto &descriptor = *mail.code.descriptor;
    const bool migrate = role == MailRole::migrate;
    const auto &callbacks = migrate ? *mail.move->plan.hook : role == MailRole::start ? descriptor.start
        : role == MailRole::receive ? descriptor.receive : descriptor.tear_down;
    const MailLease image = migrate ? MailLease(*mail.move->plan.owner) : mail.code.image;
    auto task = std::make_unique<OresSourceTaskContextV1>();
    task->owner = &context;
    task->home = &actor;
    task->image = image.get();
    task->id = context.new_handle();
    task->prepare_v2 = callbacks.prepare;
    task->init = callbacks.init;
    task->resume = callbacks.resume;
    task->retire = callbacks.retire;
    const auto id = task->id;
    mail.frames.emplace(id, MailFrame{image, std::move(task), role});
    if (role == MailRole::receive) {
        ++mail.receives;
        mail_event(context, &actor, MailEventKind::receive, 0, message.sequence);
    } else
        mail.exclusive = id;
    ATTO_SCHEDULE_RECORD("B %lld %lld %d %llu %llu", (long long)id, (long long)actor.id, static_cast<int>(role),
                         (unsigned long long)message.sequence, (unsigned long long)message.ordinal);
    mail_run(context, actor, id, false, &message);
    wipe(message.payload);
}
void mail_resume(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id, OresNativeWakeOutcome outcome) {
    auto &mail = *actor.mail;
    const auto found = mail.frames.find(id);
    if (found == mail.frames.end())
        return;
    auto &task = *found->second.task;
    if (outcome != ORES_NATIVE_WAKE_READY &&
        (outcome == ORES_NATIVE_WAKE_CANCELLED || !mark_readiness_failure(context, task.pending))) {
        const auto role = found->second.role;
        mail_event(context, &actor, MailEventKind::panic_notice);
        mail_abandon_frame(context, mail, id);
        if (role == MailRole::receive)
            mail_failed(context, actor);
        else
            mail_end(context, actor, true);
    } else if (complete_pending(context, task.pending))
        mail_run(context, actor, id, true, nullptr);
    else
        mail_arm(context, actor, task);
}
// Between turns the state is committed and no hook is running, so new frames
// may start on other code. Frames that are suspended keep theirs. True when the
// state has to migrate first and nothing of the old code is left running.
bool mail_adopt_locked(MailActor &mail) {
    if (mail.adopted == mail.generation || mail.exclusive || mail.holder || mail.unread)
        return false;
    if (mail.moving)
        return mail.started && mail.frames.empty();
    mail.code = mail.route;
    mail.adopted = mail.generation;
    return false;
}
// Ends every lane callback: keep going while there is runnable work, and
// retire the physical actor once no wake can still name it.
void mail_next(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (mail.ended) {
        if (mail.tickets || actor.stopped)
            return;
        actor.stopped = actor.retired = true;
        require(ores_native_actor_scheduler_stop_sealed(context.scheduler, actor.ref));
        mail_notify_locked(context, mail);
        if (!context.mail_outstanding)
            publish_waiter(context, context.drain_waiter);
        context.finished.notify_all();
        return;
    }
    if (!mail.spawned && !mail.forced)
        return;
    const bool move = mail_adopt_locked(mail);
    const auto maximum = mail.code.descriptor->serial ? 1 : mail_live_receives;
    const bool idle = !mail.exclusive && !mail.holder;
    if (mail.forced || move || (!mail.holder && !mail.held.empty()) || (idle && !mail.started) ||
        (idle && (!mail.moving || mail.unread) && !mail.inbox.empty() && mail.receives < maximum) ||
        (idle && mail.stopping && !mail.outstanding))
        mail_kick_locked(context, actor);
}
void mail_turn(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    MailMessage message;
    bool forced = false, move = false, receive = false, finish = false;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        mail.kicked = false;
        if (mail.ended || (!mail.spawned && !mail.forced))
            return;
        forced = mail.forced;
        if (!forced && mail_adopt_locked(mail)) {
            move = true;
            mail.move = std::make_unique<MailMove>();
            mail.move->to = mail.route;
            mail.move->generation = mail.generation;
        }
        const bool idle = !forced && !move && mail.started && !mail.exclusive && !mail.holder && mail.held.empty();
        if (idle && (!mail.moving || mail.unread) && !mail.inbox.empty() && mail.receives < (mail.code.descriptor->serial ? 1 : mail_live_receives)) {
            message = std::move(mail.inbox.front());
            mail.inbox.pop_front();
            if (mail.unread && !mail_readable(message, mail.route.message_type(mail.type)))
                --mail.unread;
            mail_translate(message, mail.code.message_type(mail.type));
            receive = true;
        } else
            finish = idle && mail.stopping && !mail.outstanding;
    }
    if (forced)
        mail_end(context, actor, false);
    else if (move)
        mail_move(context, actor);
    else if (receive)
        mail_begin(context, actor, MailRole::receive, std::move(message));
    else if (finish && mail.code.descriptor->tear_down.init)
        mail_begin(context, actor, MailRole::tear_down);
    else if (finish)
        mail_end(context, actor, false);
    else if (!mail.holder && !mail.held.empty()) {
        const auto [id, outcome] = mail.held.front();
        mail.held.pop_front();
        mail_resume(context, actor, id, outcome);
    } else if (!mail.started && !mail.exclusive)
        mail_begin(context, actor, MailRole::start);
    mail_next(context, actor);
}
void mail_wake(OresSourceRootContextV1 &context, LocalActor &actor, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
    auto &mail = *actor.mail;
    require(mail.tickets);
    --mail.tickets;
    const auto id = static_cast<int64_t>(ticket.continuation_slot - 2);
    const auto found = mail.frames.find(id);
    bool forced = false;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        forced = mail.forced;
    }
    if (found != mail.frames.end() && !forced) {
        auto &task = *found->second.task;
        require(task.ticket.slot_generation == ticket.slot_generation && task.generation == ticket.continuation_generation);
        task.ticket = {};
        if (mail.holder && mail.holder != id)
            mail.held.emplace_back(id, outcome);
        else
            mail_resume(context, actor, id, outcome);
    }
    mail_next(context, actor);
}
#if defined(ORES_SOURCE_HAS_MAIL_ACTORS) && ORES_SOURCE_HAS_MAIL_ACTORS
// Checks a guest's descriptor table and numbers its actor names.
bool mail_admit_table(OresSourceRootContextV1 &context, MailImage &image, const OresSourceMailActorDescriptorV1 *table,
                      uint64_t count) {
    if (!table || !count || count > 4096)
        return false;
    const auto valid = [](const OresSourceMailCallbacksV1 &callbacks) {
        return callbacks.prepare && callbacks.init && callbacks.resume && callbacks.retire;
    };
    std::map<std::string, size_t> seen;
    for (uint64_t i = 0; i < count; ++i) {
        const auto &descriptor = table[i];
        if (descriptor.abi_version != ORES_SOURCE_MAIL_ACTOR_ABI_V1 || descriptor.struct_size != sizeof descriptor ||
            !descriptor.name_utf8 || !descriptor.name_bytes || descriptor.name_bytes > 1024 ||
            !valid_text({descriptor.name_utf8, descriptor.name_bytes}) || !descriptor.messages ||
            !descriptor.message_count || descriptor.message_count > 64 || descriptor.init_count > 16 ||
            descriptor.state_count > 64 || descriptor.serial > 1 || !valid(descriptor.start) || !valid(descriptor.receive) ||
            (descriptor.tear_down.init && !valid(descriptor.tear_down)))
            return false;
        for (uint64_t j = 0; j < descriptor.message_count; ++j)
            if (!ores::source_transfer::valid_layout(descriptor.messages[j]))
                return false;
        for (uint64_t j = 0; j < descriptor.init_count; ++j)
            if (!ores::source_transfer::valid_layout(descriptor.init_shapes[j]))
                return false;
        for (uint64_t j = 0; j < descriptor.state_count; ++j)
            if (descriptor.state_kinds[j] < ORES_SOURCE_MAIL_STATE_INT || descriptor.state_kinds[j] > ORES_SOURCE_MAIL_STATE_ARRAY)
                return false;
        // Two modules may each have an actor of this name; they stay apart.
        std::string name(descriptor.name_utf8, descriptor.name_bytes);
        if (const auto copy = seen[name]++)
            name += "\n" + std::to_string(copy);
        image.descriptors.push_back(&descriptor);
        const auto type = context.mail_types.emplace(std::move(name), context.mail_types.size()).first->second;
        image.types.push_back(type);
        if (image.by_type.size() <= type)
            image.by_type.resize(type + 1);
        image.by_type[type] = &descriptor;
    }
    return true;
}
#endif
bool load_mail_descriptors(OresSourceRootContextV1 &context) {
#if defined(ORES_SOURCE_HAS_MAIL_ACTORS) && ORES_SOURCE_HAS_MAIL_ACTORS
    auto program = std::make_shared<MailImage>();
    program->id = 1;
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
    program->contracts = atto_source_mail_contract_table_v1;
    program->schemas = atto_source_mail_schema_table_v1;
#endif
    if (!mail_admit_table(context, *program, oreslang_source_mail_actor_table_v1, oreslang_source_mail_actor_count_v1))
        return false;
    if (program->contracts && !mail_read_types(context, *program))
        return false;
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    for (size_t i = 0; atto_schedule_active() && i < program->types.size(); ++i) {
        const auto &descriptor = *program->descriptors[i];
        const auto &contract = atto_source_mail_contract_table_v1[i];
        const auto text = [](const char *data, uint64_t bytes) { return std::string(data, bytes); };
        atto_schedule_record("N %zu %s", program->types[i], text(descriptor.name_utf8, descriptor.name_bytes).c_str());
        atto_schedule_record("n %zu state %s", program->types[i], text(contract.state, contract.state_bytes).c_str());
        atto_schedule_record("n %zu messages %s", program->types[i], text(contract.messages, contract.message_bytes).c_str());
        atto_schedule_record("n %zu mailbox %zu", program->types[i], mail_capacity);
    }
#endif
    context.mail_program = program.get();
    context.mail_images.push_back(std::move(program));
    context.mail_slots.assign(max_actor_slots + 1, nullptr);
#else
    (void)context;
#endif
    return true;
}
MailActor *current_mail() {
    return active_task && active_task->home && task_on_lane(*active_task) ? active_task->home->mail.get() : nullptr;
}
