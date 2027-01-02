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
public:
    Dispatch(Inbox &store, I id) : inbox(store), actor(id), epoch(store.owner_epoch()),
        ref(atto_host_actor_spawn_scoped(store.kind(id), store.tenant_id())) {
        require(ref > 0, "native spawn refused");
    }
    Dispatch(const Dispatch &) = delete;
    Dispatch &operator=(const Dispatch &) = delete;

    bool one(std::chrono::milliseconds timeout) {
        require(inbox.owner_epoch() == epoch && timeout.count() > 0, "invalid dispatch");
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
        auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            atto_host_ticket_state_v1 state{};
            require(!atto_host_actor_ticket_snapshot(ref,ticket,&route,&state), "ticket lost");
            if (state == ATTO_TICKET_PROCESSED) break;
            require(std::chrono::steady_clock::now() < deadline, "worker timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // A returning handler is the contractual completion boundary for this
        // scalar profile. It says nothing about commits in an external system.
        inbox.processed(actor,*h);
        require(!atto_host_actor_ticket_release(ref,ticket,&route), "ticket release failed");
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
        for (auto id : store.actors())
            workers.emplace_back(id,std::make_unique<Dispatch>(store,id));
    }
    // One bounded round. Uncertain work on one actor must not stall others.
    RecoveryStep pump(std::chrono::milliseconds timeout) {
        RecoveryStep result;
        for (auto &worker : workers) {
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
} // namespace atto::theatre
