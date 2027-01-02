// Checks the life of general actors against the shared state machines of a
// supervisor and its child (docs/ACTOR_BOUNDARY_CHECK_V1.md). Included by
// NativeSourceMailActorsV1.inc. Only a runtime that is built with
// ATTO_SOURCE_ACTOR_BOUNDARY, for tests, has any of this.
//
// The runtime says what happens to an actor, and this steps both machines. It
// decides nothing. The process stops when something happens that the table does
// not allow in that state. A copy that only compares, and a saved actor, which
// its host loads for one message, are left out.
#if defined(ATTO_SOURCE_ACTOR_BOUNDARY) && ATTO_SOURCE_ACTOR_BOUNDARY
#define ATTO_BOUNDARY(mail, ...) \
    do { \
        if (!(mail).hidden && !(mail).lane) \
            (mail).boundary.__VA_ARGS__; \
    } while (false)
// An event that the runtime has taken in `life` as well. mailbox_mutex is held.
#define ATTO_BOUNDARY_LIFE(mail, ...) \
    do { \
        ATTO_BOUNDARY(mail, __VA_ARGS__); \
        ATTO_BOUNDARY(mail, agrees((mail).name, (mail).life)); \
    } while (false)
// What it has seen, for a test to tell which rules it covers: a line for each
// rule in the file that ATTO_BOUNDARY_RULES names, when the program ends.
struct BoundaryRules {
    std::atomic<bool> child[std::size(atto_child_rows_v1)] = {}, slot[std::size(atto_slot_rows_v1)] = {};
    ~BoundaryRules() {
        const char *const path = std::getenv("ATTO_BOUNDARY_RULES");
        std::FILE *const file = path ? std::fopen(path, "a") : nullptr;
        if (!file)
            return;
        for (size_t i = 0; i < std::size(child); ++i)
            if (const auto &row = atto_child_rows_v1[i]; child[i])
                std::fprintf(file, "child %s %s %s\n", atto_child_state_names_v1[row.state], atto_child_event_names_v1[row.event], atto_child_guard_names_v1[row.guard]);
        for (size_t i = 0; i < std::size(slot); ++i)
            if (const auto &row = atto_slot_rows_v1[i]; slot[i])
                std::fprintf(file, "slot %s %s %s\n", atto_slot_state_names_v1[row.state], atto_slot_event_names_v1[row.event], atto_slot_guard_names_v1[row.guard]);
        std::fclose(file);
    }
};
BoundaryRules boundary_rules;
class MailBoundary {
    std::mutex lock_; // the innermost one: nothing is called with it
    uint8_t child_ = boundary_none, slot_ = ATTO_SLOT_INITIAL_V1;
    size_t open_ = 0, limit_ = 1;
    std::array<std::pair<bool, uint8_t>, 24> trail_{}; // the last events; true: of the child
    size_t events_ = 0;

    [[noreturn]] void fail(const std::string &name, const char *event) {
        std::string text = "atto: actor " + name + ": `" + event + "` cannot happen here: child=" +
            (child_ == boundary_none ? "-" : atto_child_state_names_v1[child_]) + " slot=" + atto_slot_state_names_v1[slot_] +
            " open=" + std::to_string(open_) + "\natto: before that:";
        for (size_t i = events_ > trail_.size() ? events_ - trail_.size() : 0; i < events_; ++i) {
            const auto &[child, seen] = trail_[i % trail_.size()];
            text += std::string(child ? " " : " slot.") + (child ? atto_child_event_names_v1[seen] : atto_slot_event_names_v1[seen]);
        }
        text += '\n';
        (void)!::write(STDERR_FILENO, text.data(), text.size());
        std::abort();
    }
    template <size_t N, class Holds>
    uint8_t step(const std::string &name, const AttoBoundaryRowV1 (&rows)[N], std::atomic<bool> (&seen)[N], const char *const *events,
                 uint8_t &state, uint8_t event, bool child, Holds holds) {
        const auto *const row = boundary_row(rows, state, event, holds);
        if (!row)
            fail(name, events[event]);
        seen[row - rows].store(true, std::memory_order_relaxed);
        trail_[events_++ % trail_.size()] = {child, event};
        state = row->target;
        return row->emit;
    }
    void slot(const std::string &name, uint8_t event, bool again = false) {
        const auto emit = step(name, atto_slot_rows_v1, boundary_rules.slot, atto_slot_event_names_v1, slot_, event, false, [&](uint8_t guard) {
            switch (guard) {
            case ATTO_SLOT_GUARD_BUDGET: return again;
            case ATTO_SLOT_GUARD_EXHAUSTED: return !again;
            // An actor is sent to other code by route(), so at any other moment nothing is due.
            case ATTO_SLOT_GUARD_ROUTE_STALE: return event == ATTO_SLOT_EVENT_PROMOTE;
            default: return event != ATTO_SLOT_EVENT_PROMOTE;
            }
        });
        if (emit == ATTO_SLOT_EMIT_START_CHILD) {
            if (child_ != boundary_none && child_ != ATTO_CHILD_STATE_DONE)
                fail(name, "start_child");
            child_ = ATTO_CHILD_INITIAL_V1;
            open_ = 0;
        } else if (emit == ATTO_SLOT_EMIT_SEND_STOP)
            child(name, ATTO_CHILD_EVENT_STOP);
        else if (emit == ATTO_SLOT_EMIT_SEND_UPGRADE)
            child(name, ATTO_CHILD_EVENT_UPGRADE);
    }
    void child(const std::string &name, uint8_t event, bool again = false) {
        const auto before = child_;
        const auto emit = step(name, atto_child_rows_v1, boundary_rules.child, atto_child_event_names_v1, child_, event, true, [&](uint8_t guard) {
            switch (guard) {
            case ATTO_CHILD_GUARD_ADMIT: return open_ < limit_;
            case ATTO_CHILD_GUARD_FULL: return open_ >= limit_;
            case ATTO_CHILD_GUARD_LAST: return open_ == 1;
            default: return open_ > 1;
            }
        });
        // The runtime only says `mail` when it has taken the message.
        if (event == ATTO_CHILD_EVENT_MAIL && (child_ == before || ++open_ > limit_))
            fail(name, "a message was taken");
        if (event == ATTO_CHILD_EVENT_TURN_END)
            --open_;
        if (child_ == ATTO_CHILD_STATE_LIVE_UPGRADING_SWITCHING && open_)
            fail(name, "the code changes while a receive is open");
        switch (emit) {
        case ATTO_CHILD_EMIT_READY: return slot(name, ATTO_SLOT_EVENT_READY);
        case ATTO_CHILD_EMIT_STOPPED: return slot(name, ATTO_SLOT_EVENT_STOPPED);
        case ATTO_CHILD_EMIT_FAILED: return slot(name, ATTO_SLOT_EVENT_FAILED, again);
        case ATTO_CHILD_EMIT_UPGRADE_OK: return slot(name, ATTO_SLOT_EVENT_UPGRADE_OK);
        case ATTO_CHILD_EMIT_UPGRADE_REFUSED: return slot(name, ATTO_SLOT_EVENT_UPGRADE_REFUSED);
        default: return;
        }
    }
    bool in(std::initializer_list<uint8_t> states) const { return std::find(states.begin(), states.end(), child_) != states.end(); }
    bool starts() const { return in({ATTO_CHILD_STATE_STARTING, ATTO_CHILD_STATE_STOPPING_STARTING}); }
    bool turns() const { return in({ATTO_CHILD_STATE_LIVE_SERVING_TURN, ATTO_CHILD_STATE_LIVE_UPGRADING_DRAINING_TURN}); }
    bool waits() const { return in({ATTO_CHILD_STATE_LIVE_SERVING_SUSPENDED, ATTO_CHILD_STATE_LIVE_UPGRADING_DRAINING_SUSPENDED}); }
    bool serves() const { return waits() || turns() || in({ATTO_CHILD_STATE_LIVE_SERVING_IDLE, ATTO_CHILD_STATE_LIVE_UPGRADING_SWITCHING}); }
    bool upgrades() const { return in({ATTO_CHILD_STATE_LIVE_UPGRADING_DRAINING_TURN, ATTO_CHILD_STATE_LIVE_UPGRADING_DRAINING_SUSPENDED, ATTO_CHILD_STATE_LIVE_UPGRADING_SWITCHING}); }

  public:
    void agrees(const std::string &name, const MailLife &life) {
        std::lock_guard<std::mutex> guard(lock_);
        if (!life.is(slot_, child_))
            fail(name, "another state in the runtime");
    }
    void spawn(const std::string &name, bool stopping) {
        std::lock_guard<std::mutex> guard(lock_);
        slot(name, ATTO_SLOT_EVENT_SPAWN);
        if (stopping)
            child(name, ATTO_CHILD_EVENT_STOP);
    }
    // From above: the program ends, or the slot is given up. It does not start again.
    void shut(const std::string &name) {
        std::lock_guard<std::mutex> guard(lock_);
        slot(name, ATTO_SLOT_EVENT_STOP);
    }
    // `stop!`: it finishes the mail it has.
    void stop(const std::string &name) {
        std::lock_guard<std::mutex> guard(lock_);
        if (child_ != boundary_none)
            child(name, ATTO_CHILD_EVENT_STOP);
    }
    void started(const std::string &name) {
        std::lock_guard<std::mutex> guard(lock_);
        child(name, ATTO_CHILD_EVENT_INIT_OK);
    }
    // Turns while it stops, or after a failure, settle what it owns. The table has no events for them.
    void mail(const std::string &name, size_t limit) {
        std::lock_guard<std::mutex> guard(lock_);
        limit_ = limit;
        if (child_ != ATTO_CHILD_STATE_STOPPING_SETTLING)
            child(name, ATTO_CHILD_EVENT_MAIL);
    }
    void suspend(const std::string &name) {
        std::lock_guard<std::mutex> guard(lock_);
        if (serves())
            child(name, ATTO_CHILD_EVENT_SUSPEND);
    }
    void resume(const std::string &name) {
        std::lock_guard<std::mutex> guard(lock_);
        if (serves())
            child(name, ATTO_CHILD_EVENT_RESUME);
    }
    // A receive is over. One that only waited for its tasks, or was cancelled, had no turn.
    void ended(const std::string &name) {
        std::lock_guard<std::mutex> guard(lock_);
        if (waits())
            child(name, ATTO_CHILD_EVENT_RESUME);
        if (serves())
            child(name, ATTO_CHILD_EVENT_TURN_END);
    }
    void failed(const std::string &name) {
        std::lock_guard<std::mutex> guard(lock_);
        child(name, starts() ? ATTO_CHILD_EVENT_INIT_FAIL : ATTO_CHILD_EVENT_PANIC);
    }
    // Everything of the incarnation is gone and the next one starts.
    void restarted(const std::string &name, bool stopping) {
        std::lock_guard<std::mutex> guard(lock_);
        child(name, ATTO_CHILD_EVENT_OWNED_SETTLED, true);
        slot(name, ATTO_SLOT_EVENT_BACKOFF_ELAPSED);
        if (stopping)
            child(name, ATTO_CHILD_EVENT_STOP);
    }
    void over(const std::string &name, bool failed) {
        std::lock_guard<std::mutex> guard(lock_);
        if (child_ == boundary_none) { // it never ran
            child_ = ATTO_CHILD_STATE_DONE;
            return;
        }
        if (failed && child_ != ATTO_CHILD_STATE_FAILING)
            child(name, starts() ? ATTO_CHILD_EVENT_INIT_FAIL : ATTO_CHILD_EVENT_PANIC);
        child(name, ATTO_CHILD_EVENT_OWNED_SETTLED);
    }
    // `due`: it is to run other code, and handles no more mail on its present code. It
    // has handled what only that can read, or the time for the change is over.
    void route(const std::string &name, bool due) {
        std::lock_guard<std::mutex> guard(lock_);
        if (due && serves() && !upgrades())
            slot(name, ATTO_SLOT_EVENT_PROMOTE);
        else if (!due && upgrades())
            child(name, ATTO_CHILD_EVENT_UPGRADE_WITHDRAWN);
    }
    void late(const std::string &name, bool cancel) {
        std::lock_guard<std::mutex> guard(lock_);
        if (upgrades() && (waits() || turns()))
            child(name, cancel ? ATTO_CHILD_EVENT_DRAIN_CANCEL : ATTO_CHILD_EVENT_DRAIN_TIMEOUT);
    }
    // An actor takes up other code before its start hook without a word to anyone.
    void switched(const std::string &name, bool done) {
        std::lock_guard<std::mutex> guard(lock_);
        if (!starts())
            child(name, done ? ATTO_CHILD_EVENT_SWITCH_OK : ATTO_CHILD_EVENT_SWITCH_FAIL);
    }
};
#else
#define ATTO_BOUNDARY(...) ((void)0)
#define ATTO_BOUNDARY_LIFE(...) ((void)0)
#endif
