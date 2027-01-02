/* Trusted-host tests, exercising the real pthread mailbox and arena. */
#include "../runtime/actor_address_v1.h"
#include "../runtime/actor_ticket_v1.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern void atto_actor_finish(void);
extern int32_t atto_actor_send(int32_t, int64_t);
extern int64_t atto_actor_state_load(int32_t);
extern void atto_actor_state_store(int32_t, int64_t);

static atomic_int entered, resume, initializations, received, admitted, delivered;
static int32_t left, right;
static atomic_int attempts, forwarded;
static const AttoAddress route = {7, 5, "service.current"};

void atto_actor_init(int32_t type) {
    assert(atto_actor_state_load(0) == 0);
    if (!type) atomic_fetch_add(&initializations, 1);
}

void atto_actor_receive(int32_t type, int64_t value, int64_t seq) {
    if (type == 0) {
        assert(seq == value);
        if (!seq) {
            atto_actor_state_store(0, 999);
            atomic_store(&entered, 1);
            while (!atomic_load(&resume)) sched_yield();
            assert(atto_actor_state_load(0) == 999);
        } else {
            assert(atomic_load(&initializations) == 2);
            assert(atto_actor_state_load(0) == seq-1);
            atto_actor_state_store(0, seq);
        }
        atomic_fetch_add(&received, 1);
    } else if (type == 2) {
        if (!seq) atto_actor_state_store(0, value);
        else {
            assert(value == atto_actor_state_load(0));
            atomic_fetch_add(&delivered, 1);
        }
    } else if (type == 3) {
        int rc = atto_actor_send_revision((uint64_t)value, 73);
        assert(rc == (seq == 1 ? 0 : -1));
        atomic_fetch_add(&attempts, 1);
    } else if (type == 4) {
        assert(value == 73);
        atomic_fetch_add(&forwarded, 1);
    } else assert(type == 1 && value == 42);
}

static void *producer(void *arg) {
    (void)arg;
    for (int i = 0; i < 4000; ++i) {
        AttoBinding b;
        assert(!atto_host_resolve(&route, &b));
        int rc = atto_host_send_address(&b, b.logical_slot);
        if (!rc) atomic_fetch_add(&admitted, 1);
        else assert(rc == -1 || rc == -2);
    }
    return NULL;
}

static void stress(void) {
    left = atto_host_actor_spawn_scoped(2, 7);
    right = atto_host_actor_spawn_scoped(2, 7);
    assert(!atto_actor_send(left, left & 65535));
    assert(!atto_actor_send(right, right & 65535));
    AttoBinding b;
    assert(!atto_host_bind(&route, left, &b));
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i) assert(!pthread_create(&threads[i], NULL, producer, NULL));
    for (int i = 0; i < 4000; ++i) {
        AttoBinding old = b;
        assert(!atto_host_transfer_address(&b, i%2 ? left : right, &b));
        assert(atto_host_send_address(&old, -1) == -1);
    }
    for (int i = 0; i < 4; ++i) assert(!pthread_join(threads[i], NULL));
    assert(atomic_load(&admitted) > 0);
}

int main(void) {
    alarm(20);
    int32_t a = atto_host_actor_spawn_scoped(0, 7);
    int32_t other = atto_host_actor_spawn_scoped(1, 8);
    int32_t pinned = atto_host_actor_spawn_scoped(1, 7);
    AttoAddress key = {7, 5, "pay.primary"}, alias = {7, 5, "pay.backup"};
    AttoBinding first, second, out[2], temp;
    assert(atto_host_bind(&key, other, &temp) == -1);
    assert(!atto_host_bind(&key, a, &first));
    assert(!atto_host_bind(&alias, a, &second));
    assert(atto_host_bind(&key, a, &temp) == -1);
    assert(atto_host_transfer_address(&first, pinned, &temp) == -1);
    assert(atto_host_addresses(7, 5, a, out, 1) == -2);
    assert(atto_host_addresses(7, 6, a, out, 2) == 0);
    assert(atto_host_addresses(8, 5, a, out, 2) == -1);
    AttoAddress bad = key;
    memset(bad.name, 'a', sizeof bad.name);
    assert(atto_host_bind(&bad, a, &temp) == -1);
    bad = (AttoAddress){7, 5, "bad..name"};
    assert(atto_host_bind(&bad, a, &temp) == -1);

    assert(!atto_host_send_address(&first, 0));
    while (!atomic_load(&entered)) sched_yield();
    for (int i = 1; i <= 64; ++i) assert(!atto_host_send_address(&first, i));
    int32_t fresh, unused;
    assert(atto_host_request_restart(8, a, &unused) == -1);
    assert(!atto_host_request_restart(7, a, &fresh));
    assert(fresh != a && atto_actor_send(a, 1) == -1);
    assert(atto_host_request_restart(7, fresh, &unused) == -2);
    assert(atto_host_addresses(7, 5, fresh, out, 2) == 2);
    assert(!atto_host_resolve(&key, &temp) && temp.revision == first.revision);
    for (int i = 65; i < 128; ++i) assert(!atto_host_send_address(&second, i));
    assert(!atto_actor_send(fresh, 128));
    assert(atto_host_send_address(&first, 129) == -2);
    assert(!atto_host_unbind(&first));
    assert(!atto_host_bind(&key, fresh, &temp));
    assert(atto_host_unbind(&first) == -1);
    atomic_store(&resume, 1);

    atto_host_receipt_route_v1 ticket_route = {1,7,1,(uint32_t)pinned,1,1,1,1,1};
    uint64_t ticket;
    assert(!atto_host_actor_send_ticket(pinned, 42, &ticket_route, &ticket));
    assert(atto_host_request_restart(7, pinned, &unused) == -2);
    atto_host_ticket_state_v1 state;
    do {
        assert(!atto_host_actor_ticket_snapshot(pinned, ticket, &ticket_route, &state));
        sched_yield();
    } while (state != ATTO_TICKET_PROCESSED);
    assert(!atto_host_actor_ticket_release(pinned, ticket, &ticket_route));
    assert(!atto_host_request_restart(7, pinned, &unused));
    int32_t sender = atto_host_actor_spawn_scoped(3, 7);
    int32_t receiver = atto_host_actor_spawn_scoped(4, 7);
    AttoBinding grant;
    assert(!atto_host_bind(&(AttoAddress){7, 5, "forward"}, receiver, &grant));
    assert(atto_host_address_access(&grant, other, 1) == -1);
    assert(atto_actor_send_revision(grant.revision, 73) == -1);
    for (int i = 0; i < 4; ++i) {
        if (i == 1) assert(!atto_host_address_access(&grant, sender, 1));
        if (i == 2) assert(!atto_host_address_access(&grant, sender, 0));
        if (i == 3) {
            assert(!atto_host_address_access(&grant, sender, 1));
            assert(!atto_host_unbind(&grant));
            assert(!atto_host_bind(&(AttoAddress){7, 5, "forward"}, receiver, &grant));
        }
        assert(!atto_actor_send(sender, (int64_t)grant.revision));
        while (atomic_load(&attempts) <= i) sched_yield();
    }
    assert(!atto_host_unbind(&grant));
    stress();
    for (unsigned i = 3; i < ATTO_ADDRESS_CAP; ++i) {
        AttoAddress extra = {8, 5, "pay.primary"};
        extra.ns += i;
        assert(!atto_host_bind(&extra, other, &temp));
    }
    assert(atto_host_bind(&(AttoAddress){8, 5, "pay.primary"}, other, &temp) == -2);
    atto_actor_finish();
    assert(atto_host_resolve(&alias, &temp) == -1);
    assert(atto_host_send_address(&second, 130) == -1);
    assert(atomic_load(&forwarded) == 1);
    assert(atomic_load(&received) == 129 && atomic_load(&initializations) == 2);
    assert(atomic_load(&admitted) == atomic_load(&delivered));
    puts("PASS Theatre addresses, turn-boundary restart, FIFO and transfer races");
}
