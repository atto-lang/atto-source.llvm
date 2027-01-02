/* Runs one Wasm module, lowered by wasm2c, as a tenant VM guest. Compiled once per module.
 *
 * Each actor gets its own Wasm instance. Its linear memory is the actor's region of the cage, so
 * actors of one module cannot collide, and fields, data and stack persist across turns. The
 * instance itself (Wasm globals, table, memory descriptor) sits in `instance` memory outside
 * the cage, where guest load and store instructions cannot name it.
 *
 * No malloc, no thread-locals, nothing that takes a lock: a kill can land anywhere in here.
 * A thread-local in a dlopen'ed library can allocate on first touch.
 */
#include "oreslang/runtime/TenantVmGuestAbi.h"
#include "guest.h"
#include "guest_clamp.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef ORES_VM_TABLE_SLOTS
#define ORES_VM_TABLE_SLOTS 0
#endif

struct w2c_env {
    wasm_rt_memory_t* memory;
    uint8_t* send_buffer;  /* the last 8 bytes of this actor's scratch */
    uint32_t send_offset;
    uint32_t region;       /* where this actor's memory starts in the cage */
};

typedef struct {
    w2c_guest instance;
    wasm_rt_memory_t memory;
    struct w2c_env env;
#if ORES_VM_TABLE_SLOTS
    wasm_rt_funcref_t table[ORES_VM_TABLE_SLOTS];
#endif
    uint32_t ready;
    uint32_t main_ran;
    uint32_t taken_over; /* the host sets it after a hot upgrade, see AttoVmKindContract */
    uint32_t migrate;    /* the host sets it in an instance that only rewrites a state for another version */
} Blob;

/* The same value for every turn of a host: its host API. Never reachable from guest code. */
static const OresVmHostApi* g_host;

/* What generated code needs from a Wasm runtime, reduced to this VM's behaviour. */
void wasm_rt_trap(wasm_rt_trap_t code) {
    (void)code;
    __atomic_load_n(&g_host, __ATOMIC_RELAXED)->trap();
    __builtin_unreachable();
}
bool wasm_rt_is_initialized(void) { return true; }
void wasm_rt_init(void) {}
uint64_t wasm_rt_grow_memory(wasm_rt_memory_t* memory, uint64_t pages) {
    (void)memory;
    (void)pages;
    return (uint64_t)-1; /* an actor's memory is fixed by its kind */
}
void wasm_rt_allocate_funcref_table(wasm_rt_funcref_table_t* table, uint32_t elements, uint32_t max_elements) {
#if ORES_VM_TABLE_SLOTS
    /* The table field lives inside its blob, and it is the only way to find the blob here. */
    Blob* blob = (Blob*)((char*)table - offsetof(Blob, instance.w2c_T0));
    if (elements > ORES_VM_TABLE_SLOTS) wasm_rt_trap(WASM_RT_TRAP_OOB);
    memset(blob->table, 0, sizeof blob->table);
    table->data = blob->table;
    table->size = elements;
    table->max_size = max_elements;
#else
    (void)table;
    (void)elements;
    (void)max_elements;
    wasm_rt_trap(WASM_RT_TRAP_OOB);
#endif
}
void wasm_rt_free_funcref_table(wasm_rt_funcref_table_t* table) { (void)table; }
wasm_rt_memory_t* w2c_env_memory(struct w2c_env* env) { return env->memory; }

/* Source actor operations. A refusal ends this VM: a source program has no way to see one, and
 * carrying on would turn a lost message into a wrong answer that looks fine. */
uint64_t w2c_env_oreslang_vm_spawn(struct w2c_env* env, uint64_t kind) {
    (void)env;
    const uint64_t reference = kind > UINT32_MAX ? 0 : __atomic_load_n(&g_host, __ATOMIC_RELAXED)->spawn((uint32_t)kind);
    if (!reference) wasm_rt_trap(WASM_RT_TRAP_OOB);
    return reference;
}
void w2c_env_oreslang_vm_send(struct w2c_env* env, uint64_t target, uint64_t message) {
    memcpy(env->send_buffer, &message, sizeof message);
    if (!__atomic_load_n(&g_host, __ATOMIC_RELAXED)->send(target, env->send_offset, sizeof message)) wasm_rt_trap(WASM_RT_TRAP_OOB);
}
void w2c_env_oreslang_vm_stop(struct w2c_env* env, uint64_t target) {
    (void)env;
    if (!__atomic_load_n(&g_host, __ATOMIC_RELAXED)->stop(target)) wasm_rt_trap(WASM_RT_TRAP_OOB);
}
/* The same for actors with typed messages, which are told of a refusal: 1 if accepted. The message is in the
 * actor's own memory. The host checks that the offset is in this actor's region, and clamps it. A service of the host can
 * also answer -1, see TenantVmGuestAbi.h. */
uint32_t w2c_env_atto_vm_send(struct w2c_env* env, uint64_t target, uint32_t at, uint32_t length) {
    if ((uint64_t)at + length > ORES_VM_MEMORY_BYTES) wasm_rt_trap(WASM_RT_TRAP_OOB);
    return (uint32_t)__atomic_load_n(&g_host, __ATOMIC_RELAXED)->send(target, env->region + at, length);
}
uint32_t w2c_env_atto_vm_stop(struct w2c_env* env, uint64_t target) {
    (void)env;
    return __atomic_load_n(&g_host, __ATOMIC_RELAXED)->stop(target) ? 1 : 0;
}

/* First turn of an actor: its memory is its region of the cage, and its instance is made once. */
static Blob* enter(const OresVmHostApi* host, void* raw, uint8_t* cage, uint32_t state) {
    if (__atomic_load_n(&g_host, __ATOMIC_RELAXED) != host) __atomic_store_n(&g_host, host, __ATOMIC_RELAXED);
    Blob* blob = (Blob*)raw;
    if (!blob->ready) {
        blob->memory.data = cage + state;
        blob->memory.pages = ORES_VM_MEMORY_BYTES / 65536;
        blob->memory.max_pages = ORES_VM_MEMORY_BYTES / 65536;
        /* The whole region: linear memory, then this turn's scratch. */
        blob->memory.size = ORES_VM_MEMORY_BYTES + ORES_VM_SCRATCH_BYTES;
        blob->env.memory = &blob->memory;
        blob->env.region = state;
        blob->env.send_offset = state + ORES_VM_MEMORY_BYTES + ORES_VM_SCRATCH_BYTES - 8;
        blob->env.send_buffer = cage + blob->env.send_offset;
        wasm2c_guest_instantiate(&blob->instance, &blob->env);
    }
    return blob;
}

/* What a restarted actor gets back: its state as of its last turn that finished. A kill can land
 * anywhere, so a turn writes the slot not in use, then flips `version` with one store. Whatever
 * happens, the slot it names is complete. Version 0 means nothing is committed yet. The host does that
 * store, together with what the turn sent, spawned and stopped. */

/* Only bounds checks show that a fault in this actor touched nothing outside it. */
#if defined(WASM_RT_MEMCHECK_BOUNDS_CHECK) && WASM_RT_MEMCHECK_BOUNDS_CHECK
#define ORES_VM_ACTOR_FLAGS (ORES_VM_KIND_COMMITS | ORES_VM_KIND_RESTARTABLE)
#else
#define ORES_VM_ACTOR_FLAGS ORES_VM_KIND_COMMITS
#endif

/* Only in test builds, to land a fault exactly in a commit, and to show the test can tell: the unsafe
 * variant writes over the slot in use, which is the bug the flip exists to prevent. */
#if defined(ORES_VM_TEST_COMMIT_FAULT_ON)
#define ORES_VM_COMMIT_FAULT_POINT(message, i) \
    do { if ((message) == ORES_VM_TEST_COMMIT_FAULT_ON && (i) == 0) wasm_rt_trap(WASM_RT_TRAP_OOB); } while (0)
#else
#define ORES_VM_COMMIT_FAULT_POINT(message, i) do {} while (0)
#endif
#if defined(ORES_VM_TEST_UNSAFE_COMMIT)
#define ORES_VM_COMMIT_SLOT(version) 1u
#else
#define ORES_VM_COMMIT_SLOT(version) (version)
#endif

#if defined(ORES_VM_SOURCE_ACTOR)
enum { STORED_FIELDS = 16 };
typedef struct {
    uint32_t version;
    uint32_t reserved;
    int64_t slots[2][STORED_FIELDS];
} Stored;

/* These actors take and return one i64. kinds.inc lists one line per actor type. */
#define ORES_VM_ACTOR(index, init, on_message, fields, field_get, field_set)                                          \
    static int64_t actor_turn_##index(const OresVmHostApi* host, void* raw, uint8_t* cage, uint64_t self, uint32_t state, \
                                      uint32_t input, uint32_t input_length, uint32_t output, uint32_t capacity) {      \
        (void)self;                                                                                                   \
        Blob* blob = enter(host, raw, cage, state);                                                                   \
        Stored* stored = (Stored*)((char*)raw + sizeof(Blob));                                                        \
        const uint32_t count = fields(&blob->instance);                                                               \
        if (count > STORED_FIELDS) wasm_rt_trap(WASM_RT_TRAP_OOB);                                                    \
        if (!blob->ready) {                                                                                           \
            init(&blob->instance);                                                                                    \
            const uint32_t version = __atomic_load_n(&stored->version, __ATOMIC_ACQUIRE);                             \
            if (version) {                                                                                            \
                for (uint32_t i = 0; i < count; ++i)                                                                  \
                    field_set(&blob->instance, i, (uint64_t)stored->slots[version & 1][i]);                           \
            }                                                                                                         \
            blob->ready = 1;                                                                                          \
        }                                                                                                             \
        int64_t message;                                                                                              \
        if (input_length != sizeof message) return -2;                                                                \
        if (capacity < sizeof message) return -3;                                                                     \
        memcpy(&message, cage + input, sizeof message);                                                               \
        const int64_t reply = (int64_t)on_message(&blob->instance, (uint64_t)message);                                \
        const uint32_t next = __atomic_load_n(&stored->version, __ATOMIC_RELAXED) + 1;                                \
        const uint32_t committed = ORES_VM_COMMIT_SLOT(next ? next : 2);                                              \
        for (uint32_t i = 0; i < count; ++i) {                                                                        \
            stored->slots[committed & 1][i] = (int64_t)field_get(&blob->instance, i);                                 \
            ORES_VM_COMMIT_FAULT_POINT(message, i);                                                                   \
        }                                                                                                             \
        host->commit(offsetof(Stored, version), committed);                                                           \
        memcpy(cage + output, &reply, sizeof reply);                                                                  \
        return sizeof reply;                                                                                          \
    }
/* The program's main: runs once, in a turn of its own kind, and replies with its result. It is not
 * restartable: it may already have spawned and sent, and running it again would do so twice. */
#define ORES_VM_MAIN(index, entry)                                                                                    \
    static int64_t main_turn(const OresVmHostApi* host, void* raw, uint8_t* cage, uint64_t self, uint32_t state,       \
                             uint32_t input, uint32_t input_length, uint32_t output, uint32_t capacity) {               \
        (void)self; (void)input; (void)input_length;                                                                  \
        Blob* blob = enter(host, raw, cage, state);                                                                   \
        blob->ready = 1;                                                                                              \
        if (blob->main_ran) return -4;                                                                                \
        if (capacity < sizeof(int64_t)) return -3;                                                                    \
        blob->main_ran = 1;                                                                                           \
        const int64_t reply = (int64_t)entry(&blob->instance);                                                        \
        memcpy(cage + output, &reply, sizeof reply);                                                                  \
        return sizeof reply;                                                                                          \
    }
#include "kinds.inc"
#undef ORES_VM_ACTOR
#undef ORES_VM_MAIN
#define ORES_VM_ACTOR(index, init, on_message, fields, field_get, field_set) \
    {actor_turn_##index, ORES_VM_MEMORY_BYTES, 0, ORES_VM_SCRATCH_BYTES, sizeof(Blob), sizeof(Stored), ORES_VM_ACTOR_FLAGS},
#define ORES_VM_MAIN(index, entry) {main_turn, ORES_VM_MEMORY_BYTES, 0, ORES_VM_SCRATCH_BYTES, sizeof(Blob), 0, 0},
static const OresVmGuestKind kinds[] = {
#include "kinds.inc"
};
#elif defined(ORES_VM_TYPED_ACTORS)
/* Actors with typed messages, as `atto-nominal-wasm --tenant-vm` of atto-source.rs compiles them. The module reads
 * and writes the messages itself. After each turn it leaves the actor's state as one block in its memory. Where the
 * block is and how long it is are the guest's word, so both are checked, and clamped in case the check is
 * mispredicted. */
typedef struct {
    uint32_t version;
    uint32_t lengths[2];
    uint16_t waits[2]; /* receives that wait for an answer, see AttoVmKindContract */
    uint64_t turns; /* messages ever given to this actor, also those whose turn failed */
    uint8_t slots[2][ORES_VM_STATE_BYTES];
} Stored;
#if defined(ORES_VM_TEST_MISPREDICT) /* test builds only, see guest_speculation.h */
#define ORES_VM_REQUIRE(ok) __builtin_assume(ok)
#else
#define ORES_VM_REQUIRE(ok) do { if (!(ok)) wasm_rt_trap(WASM_RT_TRAP_OOB); } while (0)
#endif
/* Otherwise the check of where the state is would wrap around. */
_Static_assert(ORES_VM_STATE_BYTES <= ORES_VM_MEMORY_BYTES, "an actor keeps more than its memory holds");
typedef u64 (*TypedTurn)(w2c_guest*, u32 input, u32 length, u32 output, u32 capacity, u64 turn);
typedef void (*Migrate)(w2c_guest*, u32 input, u32 length);
static void no_migration(w2c_guest* guest, u32 input, u32 length) {
    (void)guest; (void)input; (void)length;
    wasm_rt_trap(WASM_RT_TRAP_OOB);
}

static uint8_t* state_block(Blob* blob, uint32_t length) {
    const uint32_t at = w2c_guest_atto_state_at(&blob->instance);
    ORES_VM_REQUIRE(at <= ORES_VM_MEMORY_BYTES - length);
    return blob->memory.data + ores_vm_clamp(at, (uint64_t)ORES_VM_MEMORY_BYTES - length + 1);
}
static void commit(const OresVmHostApi* host, Blob* blob, Stored* stored) {
    uint32_t length = w2c_guest_atto_state_length(&blob->instance);
    if (!length) { /* it still waits for its arguments */
        host->commit(offsetof(Stored, version), __atomic_load_n(&stored->version, __ATOMIC_RELAXED));
        return;
    }
    ORES_VM_REQUIRE(length <= ORES_VM_STATE_BYTES);
    length = (uint32_t)ores_vm_clamp(length, ORES_VM_STATE_BYTES + 1u);
    const uint8_t* block = state_block(blob, length);
    const uint32_t next = __atomic_load_n(&stored->version, __ATOMIC_RELAXED) + 1;
    const uint32_t committed = ORES_VM_COMMIT_SLOT(next ? next : 2);
    memcpy(stored->slots[committed & 1], block, length / 2);
    ORES_VM_COMMIT_FAULT_POINT(blob->ready ? stored->turns : 0, 0); /* once, not again when it restarts */
    memcpy(stored->slots[committed & 1] + length / 2, block + length / 2, length - length / 2);
    stored->lengths[committed & 1] = length;
#if defined(ORES_VM_WAITS)
    const uint32_t waits = w2c_guest_atto_waiting(&blob->instance);
    stored->waits[committed & 1] = (uint16_t)(waits < UINT16_MAX ? waits : UINT16_MAX);
#endif
    host->commit(offsetof(Stored, version), committed);
}
static void restore(Blob* blob, const Stored* stored, uint32_t version) {
    const uint32_t length = stored->lengths[version & 1];
    memcpy(state_block(blob, length), stored->slots[version & 1], length);
    w2c_guest_atto_restore(&blob->instance, length);
}
/* `run` and `migrate` are constants at every call, so this has no indirect call left. */
static inline __attribute__((always_inline)) int64_t typed_turn(TypedTurn run, Migrate migrate, const OresVmHostApi* host, void* raw,
        uint8_t* cage, uint32_t state, uint32_t input, uint32_t input_length, uint32_t output, uint32_t capacity) {
    Blob* blob = enter(host, raw, cage, state);
    Stored* stored = (Stored*)((char*)raw + sizeof(Blob));
    if (blob->migrate) { /* this instance has no other turn */
        const uint32_t version = __atomic_load_n(&stored->version, __ATOMIC_ACQUIRE);
        if (!version) return 0; /* it has stored nothing yet, in any form */
        restore(blob, stored, version);
        migrate(&blob->instance, input - state, input_length);
        commit(host, blob, stored);
        return 0;
    }
    if (!blob->ready) {
        const uint32_t version = __atomic_load_n(&stored->version, __ATOMIC_ACQUIRE);
        if (version) restore(blob, stored, version);
        /* The start hook, in a turn of its own: a message that fails does not undo it. An actor that only got new code has
         * started before, unless it had no turn yet that it could keep. */
        if (!blob->taken_over || !version) {
            if (run(&blob->instance, input - state, 0, output - state, capacity, stored->turns)) wasm_rt_trap(WASM_RT_TRAP_OOB);
            commit(host, blob, stored);
        }
        blob->ready = 1;
    }
    if (!input_length) return -2; /* to the module this means a start, which is not for others to send */
    const uint64_t turns = ++stored->turns;
    const int64_t reply = (int64_t)run(&blob->instance, input - state, input_length, output - state, capacity, turns);
    if (reply >= 0) commit(host, blob, stored);
    return reply;
}
/* The module's function gets a wrapper, so that the C compiler checks how it is called. */
#define ORES_VM_ACTOR(index, run, migrate)                                                                            \
    static void actor_migrate_##index(w2c_guest* guest, u32 input, u32 length) { migrate(guest, input, length); }     \
    static int64_t actor_turn_##index(const OresVmHostApi* host, void* raw, uint8_t* cage, uint64_t self, uint32_t state, \
                                      uint32_t input, uint32_t input_length, uint32_t output, uint32_t capacity) {      \
        (void)self;                                                                                                   \
        return typed_turn(run, actor_migrate_##index, host, raw, cage, state, input, input_length, output, capacity);                         \
    }
/* Like the main above: not restartable, and it keeps nothing. */
#define ORES_VM_MAIN(index, run)                                                                                      \
    static int64_t main_turn(const OresVmHostApi* host, void* raw, uint8_t* cage, uint64_t self, uint32_t state,       \
                             uint32_t input, uint32_t input_length, uint32_t output, uint32_t capacity) {               \
        (void)self; (void)input; (void)input_length;                                                                  \
        Blob* blob = enter(host, raw, cage, state);                                                                   \
        blob->ready = 1;                                                                                              \
        if (blob->main_ran) return -4;                                                                                \
        blob->main_ran = 1;                                                                                           \
        return (int64_t)run(&blob->instance, 0, 0, output - state, capacity, 1);                                      \
    }
#include "kinds.inc"
#undef ORES_VM_ACTOR
#undef ORES_VM_MAIN
#define ORES_VM_ACTOR(index, run, migrate) \
    {actor_turn_##index, ORES_VM_MEMORY_BYTES, 0, ORES_VM_SCRATCH_BYTES, sizeof(Blob), sizeof(Stored), ORES_VM_ACTOR_FLAGS},
#define ORES_VM_MAIN(index, run) {main_turn, ORES_VM_MEMORY_BYTES, 0, ORES_VM_SCRATCH_BYTES, sizeof(Blob), 0, 0},
static const OresVmGuestKind kinds[] = {
#include "kinds.inc"
};
#else
/* The module speaks the turn ABI directly, with offsets relative to its own memory. */
static int64_t turn(const OresVmHostApi* host, void* raw, uint8_t* cage, uint64_t self, uint32_t state, uint32_t input,
                    uint32_t input_length, uint32_t output, uint32_t capacity) {
    Blob* blob = enter(host, raw, cage, state);
    blob->ready = 1;
    return (int64_t)w2c_guest_turn(&blob->instance, self, 0, input - state, input_length, output - state, capacity);
}
static const OresVmGuestKind kinds[] = {{turn, ORES_VM_MEMORY_BYTES, 0, ORES_VM_SCRATCH_BYTES, sizeof(Blob), 0, 0}};
#endif

__attribute__((visibility("default"))) const OresVmGuestModule ores_vm_guest_module = {
    ORES_VM_GUEST_ABI_VERSION, sizeof kinds / sizeof kinds[0], kinds};

#if defined(ATTO_VM_HAS_CONTRACT)
/* One line for each kind: the digests of its interface and of its state, its messages, and how its state can change. */
#define ATTO_VM_TAKEN_OVER_AT offsetof(Blob, taken_over)
#define ATTO_VM_MIGRATE_AT offsetof(Blob, migrate)
#if defined(ORES_VM_WAITS)
#define ATTO_VM_WAITS_AT offsetof(Stored, waits)
#else
#define ATTO_VM_WAITS_AT 0
#endif
static const AttoVmKindContract contracts[] = {
#include "contract.inc"
};
#define ATTO_VM_MESSAGE_START_BYTES 115 /* `Wire::start` of lower-guest */
_Static_assert(sizeof contracts / sizeof contracts[0] == sizeof kinds / sizeof kinds[0], "a contract for each kind");
__attribute__((visibility("default"))) const AttoVmGuestContract atto_vm_guest_contract = {
    ATTO_VM_CONTRACT_VERSION, sizeof contracts / sizeof contracts[0], contracts, ATTO_VM_MESSAGE_START_BYTES};
#endif
