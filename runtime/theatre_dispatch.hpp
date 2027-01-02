#pragma once
#include "theatre_inbox.hpp"
#include <chrono>
#include <thread>
extern "C" {
#include "actor_ticket_v1.h"
}

namespace atto::theatre {
// Trusted blocking adapter for a dedicated controller thread. Never run this
// from a guest, carrier, registry lock or an actor handler. Install one per
// logical actor after fencing prior execution. Native refs stay process-local.
class Dispatch {
    Inbox &inbox;
    const I actor, epoch;
    const int32_t ref;
    struct Receipt {
        atto_host_receipt_route_v1 route;
        uint64_t ticket;
    };
    std::optional<Receipt> pending;

    bool terminal() const {
        atto_host_ticket_state_v1 state{};
        require(!atto_host_actor_ticket_snapshot(ref,pending->ticket,&pending->route,&state), "ticket lost");
        return state == ATTO_TICKET_PROCESSED;
    }
    void release() {
        require(!atto_host_actor_ticket_release(ref,pending->ticket,&pending->route), "ticket release failed");
        pending.reset();
    }
public:
    Dispatch(Inbox &store, I id) : inbox(store), actor(id), epoch(store.owner_epoch()),
        ref(atto_host_actor_spawn_scoped(store.kind(id), store.tenant_id())) {
        require(ref > 0, "native spawn refused");
    }
    Dispatch(const Dispatch &) = delete;
    Dispatch &operator=(const Dispatch &) = delete;

    // A timeout leaves the original delivery in doubt. Reap only the local
    // terminal ticket. A new owner must still reconcile the durable head.
    bool reap() {
        if (!pending) return true;
        if (!terminal()) return false;
        release();
        return true;
    }

    bool one(std::chrono::milliseconds timeout) {
        require(inbox.owner_epoch() == epoch && timeout.count() > 0, "invalid dispatch");
        require(reap(), "prior handler still running");
        auto h = inbox.start(actor);
        if (!h) return false;
        auto u = [](I n) { return static_cast<uint64_t>(n); };
        atto_host_receipt_route_v1 route{1,u(inbox.tenant_id()),u(epoch),u(ref),
            u(ref >> 16),u(h->sequence),u(epoch),u(h->id),u(h->attempt)};
        uint64_t ticket = 0;
        if (atto_host_actor_send_ticket(ref,h->value,&route,&ticket) != 0) {
            inbox.rejected_before_enqueue(actor,*h);
            throw std::runtime_error("native admission refused");
        }
        pending = Receipt{route,ticket};
        auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!terminal()) {
            require(std::chrono::steady_clock::now() < deadline, "worker timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // A returning handler is the contractual completion boundary for this
        // scalar profile. It says nothing about commits in an external system.
        try {
            inbox.processed(actor,*h);
        } catch (...) {
            // Losing the ledger epoch cannot undo physical completion. Release
            // the incarnation pin but propagate the failed durable outcome.
            release();
            throw;
        }
        release();
        return true;
    }
};

struct RecoveryStep {
    size_t processed = 0;
    std::vector<I> blocked;
};

// Instantiate once in a fresh process after verifying the deployment and
// fencing its predecessor. Expose ingress only after construction succeeds.
// A failed partial spawn requires process shutdown before another attempt.
class Recovery {
    Inbox &store;
    std::vector<std::pair<I,std::unique_ptr<Dispatch>>> workers;
public:
    Recovery(Inbox &db, I expected_epoch) : store(db) {
        store.takeover(expected_epoch);
        for (auto id : store.actors()) {
            if (store.transactional(id)) continue;
            workers.emplace_back(id,std::make_unique<Dispatch>(store,id));
        }
    }
    // Can be called even after losing database authority. Check every actor.
    bool reap() {
        bool quiet = true;
        for (auto &worker : workers)
            if (!worker.second->reap()) quiet = false;
        return quiet;
    }
    // One bounded round. Uncertain work on one actor must not stall others.
    RecoveryStep pump(std::chrono::milliseconds timeout) {
        RecoveryStep result;
        for (auto &worker : workers) {
            if (!worker.second->reap()) {
                result.blocked.push_back(worker.first);
                continue;
            }
            auto h = store.inspect(worker.first);
            if (!h) continue;
            if (h->phase != "queued") {
                result.blocked.push_back(worker.first);
                continue;
            }
            if (worker.second->one(timeout)) ++result.processed;
        }
        return result;
    }
};

// Run independently of physical worker callbacks. A full target only delays
// its own relay. The host supplies a pure decision function by logical ID.
struct TurnRound {
    size_t relayed = 0, processed = 0;
    std::vector<I> blocked;
};
template<class Decide> TurnRound pump_turns(Inbox &store, Decide decide) {
    TurnRound round;
    const auto ids = store.actors();
    for (I id : ids) {
        if (!store.transactional(id)) continue;
        try {
            if (store.atomic_turn(id,[&](I state, I value) {
                return decide(id,state,value);
            })) ++round.processed;
        } catch (const Inbox::OutboxFull &) {
            round.blocked.push_back(id);
        }
    }
    for (I id : ids) {
        if (!store.pending_for(id)) continue;
        if (store.relay_one(id, false)) ++round.relayed;
        else if (store.pending_for(id)) round.blocked.push_back(id);
    }
    return round;
}
} // namespace atto::theatre
