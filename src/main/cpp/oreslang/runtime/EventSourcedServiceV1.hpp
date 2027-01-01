#pragma once
// Runs event-sourced durable actors on the actor runtime.
//
// Each open actor has a lane, which is one runtime actor. It decides there, and then
// gives its thread back while a storage actor in another pool writes the data. The
// reply comes when the data is safe. Until then the lane takes no other command,
// but every other actor can run. The service starts no threads of its own.
//
// The host opens the VM and passes on the callbacks for the slots that the service
// uses. tests/event_sourced_service_v1_host.cpp shows how.
#include "EventSourcedActorV1.hpp"
#include "oreslang/runtime/NativeOresVM.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>

namespace atto::event_sourced_v1 {
/// Names one opened actor. It stays invalid after close, even if the lane is used again.
struct ActorId {
    std::size_t lane = 0;
    std::uint64_t generation = 0;
};

enum class Admission {
    Accepted,
    /// The queue of this actor is full, or all lanes are in use. Try again later.
    Full,
    /// The service is shutting down, or the actor is not open.
    Closed
};

/// What a start gives: the recovered version and state, or why it failed.
struct Opened {
    std::string error;
    std::int64_t version = 0, replayed = 0;
    Bytes state;
};

/// Callbacks run on the actor's lane, so they must not block. They may submit more work.
class Service {
public:
    /// Something to send. It is on disk already. Call confirm() when its receiver has
    /// stored it. Until then, each new owner of the actor gets it again. This owner gets
    /// it once, so the host must keep it until that works.
    using OnEffect = std::function<void(ActorId, const Effect&)>;
    using OnReply = std::function<void(Reply)>;
    using OnOpen = std::function<void(const Opened&)>;
    using OnClose = std::function<void()>;

    struct Place {
        /// Lanes use the slots from first_lane on. Their queue is the domain's mailbox.
        OresNativeVMDomain lane_domain = ORES_NATIVE_VM_SHARED;
        std::size_t first_lane = 0, lanes = 1;
        /// Blocking storage work happens here, with one slot for each store. The mailbox
        /// needs room for two entries more than the lanes that share a store: one for
        /// each lane, one that storage is finishing while its lane already sends the next,
        /// and one from renew().
        OresNativeVMDomain storage_domain = ORES_NATIVE_VM_TRUSTED_PRIVATE;
        std::size_t first_storage_slot = 0;
    };

    /// The stores lead to the same journal and have the same tenant. The lanes share them
    /// evenly, and each store does one thing at a time. Only this service uses them.
    Service(const std::vector<Storage*>& stores, Place place, OnEffect on_effect = {}, Probe probe = {})
        : place_(place), on_effect_(std::move(on_effect)), probe_(std::move(probe)), desks_(stores.size()), lanes_(place.lanes) {
        for (std::size_t i = 0; i < stores.size(); ++i) desks_[i].store = stores[i];
        for (std::size_t i = place.lanes; i > 0; --i) free_.push_back(i - 1);
    }
    Service(Storage& store, Place place, OnEffect on_effect = {}, Probe probe = {})
        : Service(std::vector<Storage*>{&store}, place, std::move(on_effect), std::move(probe)) {}
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    /// Call once, after opening the VM and before any other use.
    void start(OresNativeVM* vm) {
        scheduler_ = ores_native_vm_host_scheduler(vm, place_.lane_domain);
        storage_ = ores_native_vm_host_scheduler(vm, place_.storage_domain);
        if (!scheduler_ || !storage_ || place_.lane_domain == place_.storage_domain || desks_.empty() ||
            ores_native_actor_scheduler_mailbox_capacity(storage_) < (lanes_.size() + desks_.size() - 1) / desks_.size() + 2) fail("INVALID_SERVICE");
        for (std::size_t i = 0; i < desks_.size(); ++i) {
            if (desks_[i].store->tenant() != desks_[0].store->tenant()) fail("INVALID_SERVICE");
            desks_[i].actor = ores_native_actor_scheduler_spawn(storage_, place_.first_storage_slot + i);
            if (!desks_[i].actor.scheduler_domain) fail("INVALID_SERVICE");
        }
        for (std::size_t i = 0; i < lanes_.size(); ++i) {
            // One message at a time, also while it waits for the disk.
            lanes_[i].actor = ores_native_actor_scheduler_spawn_with_receive_limit(scheduler_, place_.first_lane + i, 1);
            if (!lanes_[i].actor.scheduler_domain) fail("INVALID_SERVICE");
        }
    }

    /// Becomes the only owner of an actor and recovers it. If another computer owns it,
    /// this waits until that one is done or silent. The program must outlive the service.
    /// The id can be used at once, because commands wait for the recovery. Close it later,
    /// also if the start failed.
    Admission open(const Program& program, std::string key, OnOpen on_open, ActorId& id) {
        auto message = std::make_unique<Message>();
        message->kind = Message::Kind::Open;
        message->program = &program;
        message->text = std::move(key);
        message->on_open = std::move(on_open);
        std::lock_guard<std::mutex> guard(lock_);
        if (closing_) return Admission::Closed;
        if (free_.empty()) return Admission::Full;
        id = {free_.back(), ++lanes_[free_.back()].next_generation};
        message->generation = id.generation;
        const Admission sent = send(id.lane, std::move(message));
        if (sent == Admission::Accepted) free_.pop_back();
        return sent;
    }

    /// Retry with the same operation ID and the same command. The command is encoded.
    Admission submit(ActorId id, std::string operation, Bytes command, OnReply on_reply) {
        auto message = std::make_unique<Message>();
        message->kind = Message::Kind::Command;
        message->generation = id.generation;
        message->text = std::move(operation);
        message->command = std::move(command);
        message->on_reply = std::move(on_reply);
        std::lock_guard<std::mutex> guard(lock_);
        if (closing_ || id.lane >= lanes_.size()) return Admission::Closed;
        return send(id.lane, std::move(message));
    }

    /// Says that the receiver has stored an effect. Repeat it unless the reply is Committed.
    Admission confirm(ActorId id, Effect effect, OnReply on_reply = {}) {
        auto message = std::make_unique<Message>();
        message->kind = Message::Kind::Confirm;
        message->generation = id.generation;
        message->effect = std::move(effect);
        message->on_reply = std::move(on_reply);
        std::lock_guard<std::mutex> guard(lock_);
        if (closing_ || id.lane >= lanes_.size()) return Admission::Closed;
        return send(id.lane, std::move(message));
    }

    /// Finishes the commands that were accepted before, and then frees the lane.
    Admission close(ActorId id, OnClose on_close = {}) {
        auto message = std::make_unique<Message>();
        message->kind = Message::Kind::Close;
        message->generation = id.generation;
        message->on_close = std::move(on_close);
        std::lock_guard<std::mutex> guard(lock_);
        if (closing_ || id.lane >= lanes_.size()) return Admission::Closed;
        return send(id.lane, std::move(message));
    }

    /// Call this several times in each lease if the storage is on other computers, also
    /// while nothing else happens. It keeps the actors here, and it tries again to open
    /// those that another computer had. It never blocks.
    void renew() {
        std::lock_guard<std::mutex> guard(lock_);
        if (!closing_) for (Desk& desk : desks_) ring(desk);
    }

    /// Finishes everything that was accepted, then stops. An actor that another computer
    /// still has does not open any more. Blocks, so call it from the host, and before
    /// closing the VM.
    void shutdown() {
        std::unique_lock<std::mutex> guard(lock_);
        if (closing_) return;
        closing_ = true;
        for (Desk& desk : desks_) ring(desk);
        idle_.wait(guard, [&] { return pending_ == 0; });
        for (const Lane& lane : lanes_) (void)ores_native_actor_scheduler_stop(scheduler_, lane.actor);
        for (const Desk& desk : desks_) (void)ores_native_actor_scheduler_stop(storage_, desk.actor);
    }

    bool owns_lane(std::size_t slot) const { return slot >= place_.first_lane && slot - place_.first_lane < lanes_.size(); }

    // The VM's callbacks for the slots of this service.

    void on_message(std::size_t slot, std::uint64_t payload) noexcept {
        Lane& lane = lanes_[slot - place_.first_lane];
        lane.current.reset(reinterpret_cast<Message*>(static_cast<std::uintptr_t>(payload)));
        Message& message = *lane.current;
        if (message.kind == Message::Kind::Open) {
            lane.generation = message.generation;
            lane.failure.clear();
            try {
                lane.machine = std::make_unique<Machine>(*message.program, desks_[0].store->tenant(), message.text);
                lane.job = lane.machine->open();
            } catch (const Error& error) { return opened(lane, error.what()); }
            return suspend(lane);
        }
        if (message.generation != lane.generation) return answer(lane, unavailable("CLOSED"));
        if (message.kind == Message::Kind::Close) {
            auto release = lane.machine ? lane.machine->release() : std::nullopt;
            if (!release) return closed(lane);
            lane.job = std::move(*release);
            return suspend(lane);
        }
        if (!lane.failure.empty()) return answer(lane, unavailable(lane.failure));
        auto step = message.kind == Message::Kind::Confirm ? lane.machine->begin_confirm(message.effect)
                                                           : lane.machine->begin(message.text, std::move(message.command));
        if (auto* reply = std::get_if<Reply>(&step)) return answer(lane, std::move(*reply));
        lane.job = std::move(std::get<Job>(step));
        suspend(lane);
    }

    void on_storage(std::size_t slot, std::uint64_t payload) noexcept {
        Desk& desk = desks_[slot - place_.first_storage_slot];
        if (payload != 0) return work(desk, *reinterpret_cast<Lane*>(static_cast<std::uintptr_t>(payload)));
        {
            std::lock_guard<std::mutex> guard(lock_);
            desk.rung = false;
        }
        try { desk.store->renew(); } catch (const Error&) {}  // The next command says what is wrong.
        for (Lane* lane : std::exchange(desk.held, {})) work(desk, *lane);
        settled();
    }

    void on_wake(std::size_t slot, OresNativeWakeTicket ticket, OresNativeWakeOutcome) noexcept {
        if (!ores_native_actor_scheduler_is_current_wake(scheduler_, ticket)) return;
        Lane& lane = lanes_[slot - place_.first_lane];
        if (!lane.current) return;  // on_cleanup was first.
        const OresNativeRetainedDataTicket retained = lane.retained;
        if (lane.current->kind == Message::Kind::Command) {
            answer(lane, lane.machine->finish(std::move(lane.outcome)));
        } else if (lane.current->kind == Message::Kind::Confirm) {
            answer(lane, lane.machine->finish_confirm(lane.outcome));
        } else if (lane.current->kind == Message::Kind::Close) {
            closed(lane);
        } else {
            try {
                if (auto next = lane.machine->recover(std::move(lane.outcome))) {
                    lane.job = std::move(*next);
                    if (to_storage(lane)) return;
                    fail("STOPPED");
                }
                opened(lane, "");
            } catch (const Error& error) { opened(lane, error.what()); }
        }
        (void)ores_native_actor_scheduler_complete_retained_data(scheduler_, retained);
    }

    /// The runtime stopped this lane while storage was working. Storage finishes, but
    /// the lane will not hear the result.
    int on_cleanup(std::size_t slot) noexcept {
        Lane& lane = lanes_[slot - place_.first_lane];
        if (!lane.current) return 1;
        lane.dropped = true;
        if (lane.current->kind == Message::Kind::Open) opened(lane, "STOPPED");
        else answer(lane, lane.machine->stop(Status::OutcomeUnknown, "STOPPED"));
        return 1;
    }

private:
    struct Message {
        enum class Kind { Open, Command, Confirm, Close } kind;
        std::uint64_t generation = 0;
        /// The key or the operation ID.
        std::string text;
        Effect effect;
        Bytes command;
        const Program* program = nullptr;
        OnReply on_reply;
        OnOpen on_open;
        OnClose on_close;
    };
    struct Lane {
        OresNativeActorRef actor{};
        std::uint64_t next_generation = 0;  // Guarded by lock_.
        // Used only on the lane.
        std::uint64_t generation = 0;
        std::unique_ptr<Machine> machine;
        std::string failure;
        std::unique_ptr<Message> current;
        OresNativeRetainedDataTicket retained{};
        // Handed to storage, and back with the wake.
        OresNativeWakeTicket wake{};
        Job job{};
        Outcome outcome;
        /// Nobody waits for the outcome any more.
        std::atomic<bool> dropped{false};
    };
    /// One store and the storage actor that uses it.
    struct Desk {
        Storage* store = nullptr;
        OresNativeActorRef actor{};
        /// Lanes whose actor belongs to another computer now. Used only on the actor.
        std::vector<Lane*> held;
        /// A message from ring() is waiting. Guarded by lock_.
        bool rung = false;
    };

    static Reply unavailable(const std::string& code) { return {Status::Unavailable, 0, false, {}, code}; }

    /// Needs lock_.
    Admission send(std::size_t lane, std::unique_ptr<Message> message) {
        const auto sent = ores_native_actor_scheduler_try_send(scheduler_, lanes_[lane].actor, reinterpret_cast<std::uintptr_t>(message.get()));
        if (sent == ORES_NATIVE_SEND_ACCEPTED) {
            (void)message.release();
            ++pending_;
            return Admission::Accepted;
        }
        return sent == ORES_NATIVE_SEND_MAILBOX_FULL || sent == ORES_NATIVE_SEND_RESOURCE_EXHAUSTED ? Admission::Full : Admission::Closed;
    }

    /// Needs lock_.
    void ring(Desk& desk) {
        if (desk.rung || ores_native_actor_scheduler_try_send(storage_, desk.actor, 0) != ORES_NATIVE_SEND_ACCEPTED) return;
        desk.rung = true;
        ++pending_;
    }
    Desk& desk_of(const Lane& lane) { return desks_[static_cast<std::size_t>(&lane - lanes_.data()) % desks_.size()]; }

    /// Does the job of a lane, on the storage actor, and wakes the lane.
    void work(Desk& desk, Lane& lane) {
        if (!lane.dropped) lane.outcome = perform(*desk.store, lane.job, probe_);
        if (lane.dropped) {
            // Nobody will close this actor, and renew() must not keep it here.
            const std::int64_t epoch = lane.job.kind == Job::Kind::Take ? lane.outcome.taken.epoch : lane.job.epoch;
            try { if (epoch) desk.store->release(lane.job.stream, epoch); } catch (const Error&) {}
        } else if (lane.outcome.error == "HELD") {
            std::lock_guard<std::mutex> guard(lock_);
            if (!closing_) return desk.held.push_back(&lane);
        }
        // The lane can continue, or the runtime can forget it, as soon as this returns.
        const OresNativeWakeTicket wake = lane.wake;
        (void)ores_native_actor_scheduler_publish_wake(scheduler_, wake, ORES_NATIVE_WAKE_READY);
    }

    /// Gives the thread back until storage is done with lane.job.
    void suspend(Lane& lane) {
        if (ores_native_actor_scheduler_retain_current_data(scheduler_, &lane.retained) && to_storage(lane)) return;
        // The runtime is stopping. Storage was not asked, so nothing was written.
        if (lane.current->kind == Message::Kind::Open) opened(lane, "STOPPED");
        else answer(lane, lane.machine->stop(Status::Unavailable, "STOPPED"));
    }

    bool to_storage(Lane& lane) {
        if (!ores_native_actor_scheduler_reserve_wake(scheduler_, lane.actor, lane.actor, 1, 1, 1, 1, &lane.wake)) return false;
        if (!ores_native_actor_scheduler_transfer_wake(scheduler_, lane.wake)) {
            (void)ores_native_actor_scheduler_cancel_wake(scheduler_, lane.wake);
            return false;
        }
        // The queue of storage has room, see Place.
        if (ores_native_actor_scheduler_try_send(storage_, desk_of(lane).actor, reinterpret_cast<std::uintptr_t>(&lane)) == ORES_NATIVE_SEND_ACCEPTED) return true;
        (void)ores_native_actor_scheduler_abort_transferred_wake(scheduler_, lane.wake);
        return false;
    }

    void opened(Lane& lane, const std::string& error) {
        const auto message = std::move(lane.current);
        Opened result{error, 0, 0, {}};
        if (error.empty()) result = {"", lane.machine->version(), lane.machine->replayed(), lane.machine->state()};
        else lane.failure = error;  // The machine is still needed to let the next owner start.
        if (message->on_open) message->on_open(result);
        publish(lane);
        settled();
    }
    void closed(Lane& lane) {
        lane.machine.reset();
        lane.generation = 0;
        {
            std::lock_guard<std::mutex> guard(lock_);
            free_.push_back(static_cast<std::size_t>(&lane - lanes_.data()));
        }
        answer(lane, unavailable("CLOSED"));
    }
    void answer(Lane& lane, Reply reply) {
        const auto message = std::move(lane.current);
        if (message->on_reply) message->on_reply(std::move(reply));
        if (message->on_close) message->on_close();
        publish(lane);
        settled();
    }
    void publish(Lane& lane) {
        if (!lane.machine || !lane.failure.empty()) return;
        const ActorId id{static_cast<std::size_t>(&lane - lanes_.data()), lane.generation};
        for (const Effect& effect : lane.machine->take_effects())
            if (on_effect_) on_effect_(id, effect);
    }
    void settled() {
        std::lock_guard<std::mutex> guard(lock_);
        if (--pending_ == 0) idle_.notify_all();
    }

    Place place_;
    OnEffect on_effect_;
    Probe probe_;
    OresNativeActorScheduler *scheduler_ = nullptr, *storage_ = nullptr;
    std::vector<Desk> desks_;
    std::vector<Lane> lanes_;
    std::mutex lock_;
    std::condition_variable idle_;
    std::vector<std::size_t> free_;
    std::size_t pending_ = 0;
    bool closing_ = false;
};
}  // namespace atto::event_sourced_v1
