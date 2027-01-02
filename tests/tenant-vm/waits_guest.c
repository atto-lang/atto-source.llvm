/* An actor whose receives wait for a service of the host, and that says so in its stored bytes. */
#include "waits_guest.h"

#include <stddef.h>

typedef struct {
    uint32_t version;
    uint16_t waits[2];
    Waiter slots[2];
} Stored;
typedef struct {
    uint32_t ready, taken_over;
} Instance;
_Static_assert(offsetof(Stored, waits) == WAITS_AT, "as the contract has it");

static void copy(Waiter* to, const Waiter* from) { __builtin_memcpy(to, from, sizeof *to); }

static int ask(const OresVmHostApi* h, uint8_t* cage, uint32_t out, int64_t kind, int64_t what, int64_t number, uint32_t length) {
    int64_t* request = ORES_VM_AT(int64_t, cage, out);
    request[0] = what;
    request[1] = 0;
    request[2] = number;
    return h->send(~(uint64_t)kind, out, length);
}

static int64_t asker(const OresVmHostApi* h, void* inst, uint8_t* cage, uint64_t self, uint32_t state, uint32_t in,
                     uint32_t in_len, uint32_t out, uint32_t cap) {
    (void)self;
    Instance* instance = (Instance*)inst;
    Stored* stored = (Stored*)((char*)inst + sizeof(Instance));
    Waiter* now = ORES_VM_AT(Waiter, cage, state);
    if (!instance->ready) {
        copy(now, &stored->slots[stored->version & 1]);
        if (!instance->taken_over) now->waits = 0; /* after a restart nothing waits */
        instance->ready = 1;
    }
    if (in_len != 24 || cap < sizeof(Waiter)) return -2;
    const int64_t *message = ORES_VM_AT(int64_t, cage, in), a = message[1], b = message[2];
    switch (message[0]) {
        case WAITS_ASK: now->said = ask(h, cage, out, a, WAITS_ASKED, b, 24); now->waits += now->said == 1; break;
        case WAITS_ASK_LARGE: now->said = ask(h, cage, out, a, WAITS_ASKED, 0, (uint32_t)b); break;
        case WAITS_ANSWER:
            now->sum += b;
            if (--now->waits == 0) now->said = ask(h, cage, out, KIND_FILES, WAITS_ENDED, now->sum, 24);
            break;
        case WAITS_READ: break;
        case WAITS_TRAP: h->trap(); break;
        case WAITS_CLAIM: now->waits = a; break;
        default: return -3;
    }
    const uint32_t next = stored->version + 1;
    copy(&stored->slots[next & 1], now);
    stored->waits[next & 1] = (uint16_t)now->waits;
    h->commit(offsetof(Stored, version), next);
    copy(ORES_VM_AT(Waiter, cage, out), now);
    return sizeof(Waiter);
}

static int64_t service(const OresVmHostApi* h, void* inst, uint8_t* cage, uint64_t self, uint32_t state, uint32_t in,
                       uint32_t in_len, uint32_t out, uint32_t cap) {
    (void)h; (void)inst; (void)cage; (void)self; (void)state; (void)in; (void)in_len; (void)out; (void)cap;
    return 0;
}

static const OresVmGuestKind kinds[] = {
    [KIND_ASKER] = {asker, 64, 0, 512, sizeof(Instance), sizeof(Stored), ORES_VM_KIND_COMMITS | ORES_VM_KIND_RESTARTABLE},
    [KIND_FILES] = {service, 16, 0, 512, sizeof(Instance), 8, 0},
    [KIND_OTHER] = {service, 16, 0, 512, sizeof(Instance), 8, 0},
};
const OresVmGuestModule waits_module = {ORES_VM_GUEST_ABI_VERSION, WAITS_KINDS, kinds};
static const AttoVmKindContract contracts[] = {
    [KIND_ASKER] = {{1}, {1}, offsetof(Instance, taken_over), 0, 0, 0, 0, 0, 0, 0, WAITS_AT},
    [KIND_FILES] = {{2}, {2}, offsetof(Instance, taken_over), 0, 0, 0, 0, 0, 0, 0, 0},
    [KIND_OTHER] = {{3}, {3}, offsetof(Instance, taken_over), 0, 0, 0, 0, 0, 0, 0, 0},
};
const AttoVmGuestContract waits_contract = {ATTO_VM_CONTRACT_VERSION, WAITS_KINDS, contracts, sizeof(int64_t)};
