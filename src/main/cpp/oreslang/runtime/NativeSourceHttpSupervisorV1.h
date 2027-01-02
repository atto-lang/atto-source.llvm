#ifndef ATTO_SOURCE_HTTP_SUPERVISOR_ABI_V1_H
#define ATTO_SOURCE_HTTP_SUPERVISOR_ABI_V1_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Compiler/runtime-private native ABI; no guest pointer capability is
 * created by these descriptors or entry arguments. 64-bit native hosts. */
typedef struct OresActorI64Heap OresActorI64Heap;
typedef struct OresSourceHttpRootContextV1 OresSourceHttpRootContextV1;

typedef void (*OresSourceHttpActorInitV1)(OresActorI64Heap*, uint64_t domain, uint64_t epoch);
typedef int64_t (*OresSourceHttpActorReceiveV1)(OresActorI64Heap*, uint64_t domain, uint64_t epoch, int64_t mail);
typedef int64_t (*OresSourceHttpActorResumeV1)(OresActorI64Heap*, uint64_t domain, uint64_t epoch, int64_t pc);

enum {
    ORES_SOURCE_HTTP_ACTOR_ABI_V1 = 1,
    ORES_SOURCE_HTTP_SHARED = 0,
    ORES_SOURCE_HTTP_ISOLATED = 1,
    ORES_SOURCE_HTTP_ORDINARY = 0,
    ORES_SOURCE_HTTP_UNARY = 1,
    ORES_SOURCE_HTTP_REENTRANT = 0,
    ORES_SOURCE_HTTP_SERIAL = 1,
};

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    const char* name_utf8;  /* immutable source-qualified name, no NUL sentinel */
    uint64_t name_bytes;
    OresSourceHttpActorInitV1 init;
    OresSourceHttpActorReceiveV1 receive_string;
    OresSourceHttpActorResumeV1 resume_string; /* nullable if no suspendable segment */
    uint64_t heap_slots;
    uint32_t execution_domain;
    uint32_t unary;
    uint32_t receive_mode;
    uint32_t terminal;
} OresSourceHttpActorDescriptorV1;

#if UINTPTR_MAX == UINT64_MAX
#ifdef __cplusplus
static_assert(sizeof(OresSourceHttpActorDescriptorV1) == 72, "HTTP actor descriptor ABI");
static_assert(offsetof(OresSourceHttpActorDescriptorV1, init) == 24, "HTTP actor init ABI");
static_assert(offsetof(OresSourceHttpActorDescriptorV1, heap_slots) == 48, "HTTP actor heap ABI");
#else
_Static_assert(sizeof(OresSourceHttpActorDescriptorV1) == 72, "HTTP actor descriptor ABI");
_Static_assert(offsetof(OresSourceHttpActorDescriptorV1, init) == 24, "HTTP actor init ABI");
_Static_assert(offsetof(OresSourceHttpActorDescriptorV1, heap_slots) == 48, "HTTP actor heap ABI");
#endif
#endif
/* Frozen compiler-emitted inventory. Runtime validates count, complete
 * source-qualified UTF-8 name uniqueness and every enum/callback/size
 * before opening the source HTTP listener. A bad index/null output/wrong
 * exact output size returns 0 without writing; success returns 1. */
uint64_t oreslang_source_http_actor_count(void);
int32_t oreslang_source_http_actor_descriptor(uint64_t index, uint64_t out_size,
    OresSourceHttpActorDescriptorV1* out);
/* `name:type;` for every state field of each descriptor, in cell order. Two
 * compiled versions of an actor share their heap only if this text is equal.
 * `?` stands for a type that cannot be kept. Only a program that takes new
 * actor code while it runs reads this table. */
typedef struct {
    const char* text;
    uint64_t bytes;
} AttoSourceHttpStateV1;
extern const AttoSourceHttpStateV1 atto_source_http_state_table_v1[];

enum {
    ORES_SOURCE_HTTP_ROOT_FAILED = 0,
    ORES_SOURCE_HTTP_ROOT_SUSPENDED = 1,
    ORES_SOURCE_HTTP_ROOT_COMPLETED = 2,
};
/* These callbacks only run under a runtime-authenticated serialized root
 * continuation on a scheduler carrier. The context retains checked root
 * storage between wakes. The runtime verifies a staged park intent when
 * a callback reports SUSPENDED, and retires root storage on terminal exit. */
int64_t oreslang_source_http_main_init(OresSourceHttpRootContextV1* context);
int64_t oreslang_source_http_main_resume(OresSourceHttpRootContextV1* context, int64_t resume_pc);
/* Exactly once on the authenticated terminal/cleanup carrier, including
 * cancellation while parked. The compiler retires its persistent native
 * array/context allocations; it cannot schedule another source wake. */
void oreslang_source_http_main_retire(OresSourceHttpRootContextV1* context);

#ifdef __cplusplus
}
#endif
#endif
