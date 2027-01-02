#pragma once
/*
 * Guest ABI v4 for code running inside an in-process tenant VM.
 *
 * Graal isolates work because guest code is produced by a trusted compiler and can only
 * name memory relative to its isolate's heap base. This is the same contract:
 *
 *   Every guest load and store MUST address
 *       cage + (uint64_t)(uint32_t)base + (uint64_t)(uint32_t)offset + disp
 *   with disp < 4 GiB, and base one of the offsets the host passed this turn. Guest code holds
 *   offsets, never host pointers. It has no libc beyond memcpy-class leaf functions, no
 *   syscalls, no writable globals that survive a turn, and no inline assembly.
 *
 * Under that rule a guest cannot form an address outside its cage: the 4 GiB addressable
 * window is followed by more than 8 GiB of guard, so any base plus offset plus displacement
 * lands in its own cage or faults, and a fault ends only this VM.
 *
 * THE RULE IS NOT ENFORCED HERE. Code that breaks it can reach every tenant in the
 * process. Whatever produces guest code (compiler pass, or validated Wasm lowered to
 * native) is therefore the security boundary, as Graal's compiler is for its isolates.
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ORES_VM_GUEST_ABI_VERSION 4u

/* The only form a guest memory access may take. */
#define ORES_VM_AT(type, cage, offset) \
    ((type*)((cage) + (uint64_t)(uint32_t)(offset)))

/* Host calls. Offsets are validated by the host; a bad one returns failure. The caller
 * is implied by the current turn, so no authority token crosses this boundary. */
typedef struct {
    uint32_t abi_version;
    /* Allocate from this actor's heap. 0 when its budget is spent. */
    uint32_t (*alloc)(uint32_t bytes, uint32_t alignment);
    /* Return an allocated block in this actor's private region. Trusted runtime
     * bitmap sidecars reject free of unallocated slots, bad alignment, bad block
     * boundaries and repeated free. For slab blocks, the supplied size/alignment
     * must resolve to the same size class (exact original payload size is not
     * recorded by ABI v4). 1 if accepted. ABI v4 still uses raw Offset32:
     * reusing an offset can make a stale value appear valid. The compiler
     * must enforce owned lifetimes; future generational handles require a
     * separate ABI version. Never treat an Offset32 as an ActorRef. */
    int (*free)(uint32_t offset, uint32_t bytes, uint32_t alignment);
    /* Copy [offset, offset+length) to an actor in THIS VM. 1 if admitted. Other tenants'
     * actors cannot be named: a reference only resolves within the caller's VM.
     *
     * The target ~kind, for a kind of this module, is the host's service of that kind in this VM. A guest that does not
     * know a reference to one reaches it so. Then 0 means that this VM has no such service, and -1 that the service does
     * not take this message, or none now. */
    int (*send)(uint64_t target, uint32_t offset, uint32_t length);
    /* New actor in this VM. 0 when refused. */
    uint64_t (*spawn)(uint32_t kind);
    /* Its queued mail still runs, then it ends. Also accepts this actor's own reference. 1 if accepted. */
    int (*stop)(uint64_t target);
    /* Ends this VM. Does not return. For checks in lowered code (Wasm `unreachable`). */
    void (*trap)(void);
    /* Only for kinds with ORES_VM_KIND_COMMITS, and only there is it sure to exist. Writes `value` to the
     * uint32_t at `stored_offset` of the stored bytes, and does everything that send, spawn and stop
     * promised since the last commit. No kill lands between the two. */
    void (*commit)(uint32_t stored_offset, uint32_t value);
} OresVmHostApi;

/* Returns the output length written at `output`, or a negative typed guest error.
 * State and heap persist across turns. Input and output are valid for this turn only.
 * `instance` is `instance_bytes` of zeroed memory private to this actor and outside the cage,
 * so guest load and store instructions cannot name it. Lowered code keeps what must not be
 * guest-writable there, such as Wasm globals and tables. */
typedef int64_t (*OresVmGuestTurn)(const OresVmHostApi* host, void* instance, uint8_t* cage, uint64_t self,
                                   uint32_t state, uint32_t input, uint32_t input_length,
                                   uint32_t output, uint32_t output_capacity);

/* A fault in a turn of this kind cannot have touched memory outside this actor's region, so the
 * actor alone can be restarted. Only lowering that proves it may set this: bounds-checked Wasm can,
 * and code that merely follows the addressing rule cannot, since it could write over a sibling. */
#define ORES_VM_KIND_RESTARTABLE 1u

/* The compiled code accepts several turns of one actor at the same time, up to the VM's limit.
 * Turns share `state`, the heap and `instance`, and have separate input and output areas. The code
 * must keep everything else a turn uses on its stack, and reach shared state only through atomics or
 * a lock built from them. A race it gets wrong can harm only its own actor. If one turn fails in a
 * way that restarts the actor, its other turns are ended too, so a lock never outlives its holder.
 * Without this flag an actor runs one turn at a time. Older hosts refuse a module that sets it. */
#define ORES_VM_KIND_CONCURRENT 2u

/* What a turn sends, spawns and stops counts only once it calls `commit`. Until then a message has its place
 * in the mailbox, so send can say whether it was accepted, but nobody gets it. What was not committed when the
 * turn ends, in whatever way, is undone: messages are dropped, new actors end, and stopped ones go on.
 * So the stored state and the messages that belong to it either both happen or neither does. Older hosts
 * refuse a module that sets this. */
#define ORES_VM_KIND_COMMITS 4u

typedef struct {
    OresVmGuestTurn turn;
    uint32_t state_bytes;
    uint32_t heap_bytes;
    uint32_t scratch_bytes; /* holds one turn's input and output; one area per parallel turn */
    uint32_t instance_bytes;
    /* What survives a restart: this many bytes right after `instance`, also outside the cage. A
     * restart clears the actor's region and instance, and the guest loads its state back from here.
     * A kill can land anywhere, so the guest must commit to it in a way a kill cannot tear. */
    uint32_t stored_bytes;
    uint32_t flags;
} OresVmGuestKind;

typedef struct {
    uint32_t abi_version;
    uint32_t kind_count;
    const OresVmGuestKind* kinds;
} OresVmGuestModule;

/* A loadable guest library exports this symbol. */
#define ORES_VM_GUEST_MODULE_SYMBOL "ores_vm_guest_module"

/* What a tenant's actors have to agree on for a hot upgrade: another version of the module that takes over the actors of
 * a running VM. A module may leave it out, and then it can neither be upgraded nor take over.
 *
 * Both are digests that the lowering makes from what the compiler wrote about the types. They are the tenant's word. A
 * wrong one harms only the actor that it is about, because the new code checks what it reads as it does after a restart.
 * After an upgrade an actor's region and instance are cleared and its stored bytes are kept, as after a restart. They
 * differ in one thing: a starting hook does not run again. So after an upgrade the host sets the uint32_t at
 * `taken_over_at` of the instance to 1, until the next restart. An actor that had stored nothing yet still has to start.
 *
 * If the state digests differ, the stored bytes have to be rewritten. The host gives a copy of them to an instance of its own,
 * with the uint32_t at `migrate_at` set to 1, and runs one turn there. Its input is the way. First a byte: 0 to carry the
 * fields over by name and start new ones from their literals, or the number of a block of this kind, counted from 1. Then 3
 * bytes for each cell of the version whose code does not run: its form, and its number in the count of the code that runs, low
 * byte first. They are in the order of the stored bytes that this turn reads, or for a downgrade block those that it
 * writes. What the turn commits is what the other version goes on with. A turn that fails changes nothing.
 *
 * An actor can have receives that wait for an answer. What they need again is in its stored bytes, and how many they are is
 * at `waits_at` there: two uint16_t, of which the one at `value & 1` belongs to what the commit of `value` stored. The host
 * reads it with that commit. While any waits, an actor that is stopped gets its answers before it ends, and
 * an upgrade does not switch the tenant. */
#define ATTO_VM_CONTRACT_VERSION 4u
typedef struct {
    uint8_t digest[32];  /* of its name and type */
    uint32_t cells;
    const char* forms;   /* what each cell holds. Null in a block: the other version knows */
    uint8_t has_literal; /* it can start without a value */
} AttoVmField;
typedef struct {
    uint8_t downgrade; /* 1: writes the fields below, for an older version. 0: reads them */
    uint32_t count;
    const AttoVmField* others; /* all fields of the other version, in the order of the code */
} AttoVmBlock;
typedef struct {
    uint8_t interface_digest[32]; /* the kind's name, and what an actor of it is started with */
    uint8_t state_digest[32];     /* the type and the layout of its stored bytes. All zero: nothing in it can be taken over */
    uint32_t taken_over_at;       /* only for kinds that can be */
    /* What it takes. Each entry is the start_bytes bytes that every message of one type starts with, and then a digest
     * of the type and of its reply's. They are in ascending order of their start, and no two have the same. */
    uint32_t message_count;
    const uint8_t* messages;
    uint32_t migrate_at;       /* 0: this kind cannot rewrite its state */
    uint32_t field_count;
    const AttoVmField* fields; /* in the order of the stored bytes */
    uint32_t block_count;
    const AttoVmBlock* blocks;
    uint32_t waits_at; /* 0: no receive of this kind waits */
} AttoVmKindContract;
typedef struct {
    uint32_t version;
    uint32_t kind_count; /* as in the module, in the same order */
    const AttoVmKindContract* kinds;
    uint32_t start_bytes; /* not 0. Shorter input is no message */
} AttoVmGuestContract;
#define ATTO_VM_MESSAGE_DIGEST_BYTES 32u
#define ATTO_VM_GUEST_CONTRACT_SYMBOL "atto_vm_guest_contract"

#ifdef __cplusplus
}
#endif
