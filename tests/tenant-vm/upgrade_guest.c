/* One version of a small program, for upgrade_test.cpp and deploy_test.cpp. VERSION tells them apart, and PADDING makes its
 * memory larger. Version 4 fails at every addition, 5 keeps its state in another form, and 6 has one more kind of actor. */
#include "oreslang/runtime/TenantVmGuestAbi.h"
#include "upgrade_guest.h"

#include <stddef.h>

#define SCRIBBLE 256 /* in the state area, where nothing else is */
typedef struct {
    uint32_t version, reserved;
    Tally slots[2];
} Stored;
typedef struct {
    uint32_t ready, taken_over, migrate;
    char padding[52 + PADDING];
} Instance;
_Static_assert(offsetof(Instance, migrate) == TALLY_MIGRATE_AT, "as the tests have it");

static void copy(Tally* to, const Tally* from) { __builtin_memcpy(to, from, sizeof *to); }

/* One turn on a copy of the stored state, for another version. */
static int64_t rewrite(const OresVmHostApi* h, Stored* stored, uint8_t* cage, uint64_t self, uint32_t state, uint32_t in, uint32_t in_len) {
    Tally* now = ORES_VM_AT(Tally, cage, state);
    const uint8_t* way = ORES_VM_AT(uint8_t, cage, in);
    if (!stored->version) return 0;
    copy(now, &stored->slots[stored->version & 1]);
    ++now->rewrites;
    now->rewriter = VERSION;
    now->way = way[0];
    now->cells = 0;
    for (uint32_t i = 1; i < in_len; ++i) now->cells += (int64_t)i * way[i];
    switch (way[0]) {
        case WAY_TIMES_TEN: now->total *= 10; break;
        case WAY_TRAP: h->trap(); break;
        case WAY_SPIN: for (;;) (void)h->free(0, 1, 1);
        case WAY_CALL_HOST:
            now->said = h->send(self, in, 24) + h->send(0, in, 24) + (h->spawn(KIND_TALLY) != 0) + h->stop(0) + h->stop(self) + (h->alloc(8, 8) != 0);
            break;
        case WAY_REFUSE: return -7;
    }
    const uint32_t next = stored->version + 1;
    copy(&stored->slots[next & 1], now);
    h->commit(offsetof(Stored, version), next);
    return 0;
}

static int64_t tally(const OresVmHostApi* h, void* inst, uint8_t* cage, uint64_t self, uint32_t state, uint32_t in,
                     uint32_t in_len, uint32_t out, uint32_t cap) {
    (void)self;
    Instance* instance = (Instance*)inst;
    Stored* stored = (Stored*)((char*)inst + sizeof(Instance));
    Tally* now = ORES_VM_AT(Tally, cage, state);
    int64_t* scribble = ORES_VM_AT(int64_t, cage, state + SCRIBBLE);
    if (instance->migrate) return rewrite(h, stored, cage, self, state, in, in_len);
    if (!instance->ready) {
        const int dirty = *scribble != 0 || now->version != 0 || instance->padding[sizeof instance->padding - 1] != 0;
        if (stored->version) copy(now, &stored->slots[stored->version & 1]);
        if (!stored->version || !instance->taken_over) ++now->starts;
        now->dirty += dirty;
        instance->ready = 1;
        instance->padding[sizeof instance->padding - 1] = 1;
        *scribble = 1;
    }
    now->version = VERSION;
    if (in_len != 24 || cap < sizeof(Tally)) return -2;
    const int64_t *message = ORES_VM_AT(int64_t, cage, in), a = message[1], b = message[2];
    switch (message[0]) {
        case TALLY_ADD:
            now->total += a;
            if (VERSION == 4) h->trap();
            now->by_new += VERSION >= 2;
            now->from_newer += b > VERSION;
            break;
        case TALLY_READ: case TALLY_LATER: break;
        case TALLY_SEND_ADD: {
            int64_t* add = ORES_VM_AT(int64_t, cage, out);
            add[0] = TALLY_ADD;
            add[1] = 1;
            add[2] = VERSION;
            for (now->said = 0; now->said < b && h->send((uint64_t)a, out, 24);) ++now->said;
            break;
        }
        case TALLY_SPIN: for (;;) (void)h->free(0, 1, 1);
        case TALLY_ADD_THEN_TRAP: now->total += a; h->trap(); break;
        case TALLY_SPAWN: now->said = (int64_t)h->spawn((uint32_t)a); break;
        default: return -3;
    }
    const uint32_t next = stored->version + 1;
    copy(&stored->slots[next & 1], now);
    h->commit(offsetof(Stored, version), next);
    copy(ORES_VM_AT(Tally, cage, out), now);
    return sizeof(Tally);
}

/* Several turns at once. Its total is in the stored bytes alone, and in the cage it counts what this code did. */
static int64_t together(const OresVmHostApi* h, void* inst, uint8_t* cage, uint64_t self, uint32_t state, uint32_t in,
                        uint32_t in_len, uint32_t out, uint32_t cap) {
    (void)h; (void)self;
    if (in_len != 24 || cap < sizeof(Tally)) return -2;
    int64_t* total = (int64_t*)((char*)inst + sizeof(Instance));
    Tally reply = {0};
    reply.version = VERSION;
    reply.total = __atomic_add_fetch(total, ORES_VM_AT(int64_t, cage, in)[1], __ATOMIC_SEQ_CST);
    reply.by_new = __atomic_add_fetch(ORES_VM_AT(int64_t, cage, state), 1, __ATOMIC_SEQ_CST);
    copy(ORES_VM_AT(Tally, cage, out), &reply);
    return sizeof reply;
}

/* Keeps nothing that could be taken over. */
static int64_t run_main(const OresVmHostApi* h, void* inst, uint8_t* cage, uint64_t self, uint32_t state, uint32_t in,
                        uint32_t in_len, uint32_t out, uint32_t cap) {
    (void)h; (void)inst; (void)self; (void)state; (void)in; (void)in_len;
    if (cap < sizeof(Tally)) return -2;
    Tally reply = {0};
    reply.version = VERSION;
    copy(ORES_VM_AT(Tally, cage, out), &reply);
    return sizeof reply;
}

static const OresVmGuestKind kinds[] = {
    [KIND_TALLY] = {tally, 512 + PADDING, 4096, 512, sizeof(Instance), sizeof(Stored), ORES_VM_KIND_COMMITS | ORES_VM_KIND_RESTARTABLE},
    [KIND_TOGETHER] = {together, 64, 0, 512, sizeof(Instance), 8, ORES_VM_KIND_CONCURRENT | ORES_VM_KIND_RESTARTABLE},
    [KIND_MAIN] = {run_main, 16, 0, 512, 0, 0, 0},
#if VERSION == 6
    [KIND_MAIN + 1] = {run_main, 16, 0, 512, 0, 0, 0},
#endif
};
static const TallyMessage messages[] = {{TALLY_ADD, {1}},  {TALLY_READ, {1}},          {TALLY_SEND_ADD, {1}},
                                        {TALLY_SPIN, {1}}, {TALLY_ADD_THEN_TRAP, {1}}, {TALLY_SPAWN, {1}}};
#define MESSAGES sizeof messages / sizeof *messages, (const uint8_t*)messages
#define NO_FIELDS 0, 0, 0, 0, 0, 0 /* and nothing waits */
static const AttoVmKindContract contracts[] = {
    [KIND_TALLY] = {{1}, {VERSION == 5 ? 9 : 1}, offsetof(Instance, taken_over), MESSAGES, NO_FIELDS},
    [KIND_TOGETHER] = {{2}, {2}, offsetof(Instance, taken_over), MESSAGES, NO_FIELDS},
    [KIND_MAIN] = {{3}, {0}, 0, 0, 0, NO_FIELDS},
#if VERSION == 6
    [KIND_MAIN + 1] = {{4}, {0}, 0, 0, 0, NO_FIELDS},
#endif
};
__attribute__((visibility("default"))) const OresVmGuestModule ores_vm_guest_module = {ORES_VM_GUEST_ABI_VERSION, sizeof kinds / sizeof *kinds, kinds};
__attribute__((visibility("default"))) const AttoVmGuestContract atto_vm_guest_contract = {ATTO_VM_CONTRACT_VERSION, sizeof contracts / sizeof *contracts, contracts, sizeof(long long)};
