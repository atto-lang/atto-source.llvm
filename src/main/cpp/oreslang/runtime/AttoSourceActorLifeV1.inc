// The life of a general actor as the shared state machines of a supervisor and its
// child (atto-common-source contracts/v1/supervisor-boundary). Included by
// NativeSourceMailActorsV1.inc.
//
// The runtime is the supervisor. `slot` is its view of the actor across restarts, and
// `child` the incarnation that is there now. They only change by an event that the
// table allows. Turns and changes of code happen inside `live`, where the runtime
// follows them by the frames and the route of the actor, so here every live actor is
// in the same state. AttoSourceActorBoundaryV1.inc follows those too, in tests.
} // namespace
#include "AttoSupervisorBoundaryV1.h"
namespace {
constexpr uint8_t boundary_none = 255;
// The row that this event takes in this state, or null if it cannot happen there.
template <size_t N, class Holds>
const AttoBoundaryRowV1 *boundary_row(const AttoBoundaryRowV1 (&rows)[N], uint8_t state, uint8_t event, Holds holds) {
    for (const auto &row : rows)
        if (row.state == state && row.event == event && (!row.guard || holds(row.guard)))
            return row.target == ATTO_BOUNDARY_NEVER_V1 ? nullptr : &row;
    return nullptr;
}
// Written with mailbox_mutex. The lane of the actor reads it without.
class MailLife {
    static constexpr uint8_t live = ATTO_CHILD_STATE_LIVE_SERVING_IDLE, present = ATTO_SLOT_STATE_PRESENT_RUNNING_STEADY;
    std::atomic<uint8_t> slot_{ATTO_SLOT_INITIAL_V1}, child_{boundary_none};

    bool child(uint8_t event, bool again = false) {
        const auto *const row = boundary_row(atto_child_rows_v1, child_, event, [](uint8_t) { return false; });
        if (!row)
            return false;
        child_ = row->target;
        switch (row->emit) {
        case ATTO_CHILD_EMIT_READY: return slot(ATTO_SLOT_EVENT_READY);
        case ATTO_CHILD_EMIT_STOPPED: return slot(ATTO_SLOT_EVENT_STOPPED);
        case ATTO_CHILD_EMIT_FAILED: return slot(ATTO_SLOT_EVENT_FAILED, again);
        default: return true;
        }
    }
    bool slot(uint8_t event, bool again = false) {
        const auto *const row = boundary_row(atto_slot_rows_v1, slot_, event, [again](uint8_t guard) {
            return guard == ATTO_SLOT_GUARD_BUDGET ? again : guard == ATTO_SLOT_GUARD_EXHAUSTED ? !again : guard == ATTO_SLOT_GUARD_ROUTE_OK;
        });
        if (!row)
            return false;
        slot_ = row->target;
        if (row->emit == ATTO_SLOT_EMIT_START_CHILD)
            child_ = ATTO_CHILD_INITIAL_V1;
        return row->emit != ATTO_SLOT_EMIT_SEND_STOP || child(ATTO_CHILD_EVENT_STOP);
    }

  public:
    // Is it in these states, or in others that it does not tell apart from them?
    bool is(uint8_t slot, uint8_t child) const {
        if (slot == ATTO_SLOT_STATE_PRESENT_RUNNING_UPGRADING)
            slot = present;
        if (child >= ATTO_CHILD_STATE_LIVE_SERVING_IDLE && child <= ATTO_CHILD_STATE_LIVE_UPGRADING_SWITCHING)
            child = live;
        return slot_ == slot && child_ == child;
    }
    bool spawned() const { return child_ != boundary_none; }
    bool starts() const { return child_ == ATTO_CHILD_STATE_STARTING || child_ == ATTO_CHILD_STATE_STOPPING_STARTING; }
    // Its start hook is over and nothing has failed.
    bool runs() const { return child_ == live || child_ == ATTO_CHILD_STATE_STOPPING_SETTLING; }
    bool fails() const { return child_ == ATTO_CHILD_STATE_FAILING; }
    bool ended() const { return child_ == ATTO_CHILD_STATE_DONE; }
    // A reserved actor that will never be spawned.
    bool given_up() const { return !spawned() && slot_ == ATTO_SLOT_STATE_STOPPED; }
    // Told from above to end, which it has not done yet: it does not restart.
    bool shut() const { return slot_ == ATTO_SLOT_STATE_PRESENT_STOPPING || given_up(); }

    // `stopping`: `stop!` came before. Whoever is told to stop passes that on to the next incarnation.
    void spawn(bool stopping) { require(slot(ATTO_SLOT_EVENT_SPAWN) && (!stopping || child(ATTO_CHILD_EVENT_STOP))); }
    void shut_down() { require(slot(ATTO_SLOT_EVENT_STOP)); }
    void stop() { require(!spawned() || child(ATTO_CHILD_EVENT_STOP)); }
    void started() { require(child(ATTO_CHILD_EVENT_INIT_OK)); }
    void failed() { require(child(starts() ? ATTO_CHILD_EVENT_INIT_FAIL : ATTO_CHILD_EVENT_PANIC)); }
    // The failed incarnation has left nothing and the next one is there, unless the
    // actor is to end. False then: over() is what remains.
    bool restarted(bool stopping) {
        if (shut())
            return false;
        require(child(ATTO_CHILD_EVENT_OWNED_SETTLED, true) && slot(ATTO_SLOT_EVENT_BACKOFF_ELAPSED) &&
                (!stopping || child(ATTO_CHILD_EVENT_STOP)));
        return true;
    }
    void over(bool failure) {
        if (!spawned()) {
            child_ = ATTO_CHILD_STATE_DONE;
            return;
        }
        if (failure && !fails())
            failed();
        require(child(ATTO_CHILD_EVENT_OWNED_SETTLED));
    }
    // A saved actor, for one message, and the copy of a comparison. The next one may be
    // another actor, so nothing of this one is left when it rests.
    void load(bool first) {
        if (shut())
            slot_ = ATTO_SLOT_STATE_PRESENT_STOPPING;
        else
            slot_ = first ? uint8_t{ATTO_SLOT_STATE_PRESENT_STARTING} : present;
        child_ = first ? uint8_t{ATTO_CHILD_INITIAL_V1} : live;
    }
    void rest() {
        slot_ = ATTO_SLOT_INITIAL_V1;
        child_ = boundary_none;
    }
};
