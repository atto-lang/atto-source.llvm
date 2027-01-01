/*
 * AttoLang Semantic Debugger v1 — Minimal Read-Only C-ABI Runtime Probe Hooks.
 *
 * Compiled into native AOT binaries only when `--emit-debug-probes` is enabled.
 * When disabled (the default), no probe declarations or calls are emitted into
 * LLVM IR and C-side ATTO_DBG_PROBE_* macros expand to zero-cost no-ops.
 *
 * Security & Read-Only Contract:
 * - Hooks are strictly read-only observation points; they never mutate guest
 *   heaps, actor mailboxes, or TenantVM capabilities.
 * - Cross-tenant authorization is enforced by the debugger agent using the
 *   explicit `tenant_vm_id` recorded on every allocation and actor-enter event.
 */
#ifndef ATTO_DEBUG_PROBES_V1_H
#define ATTO_DEBUG_PROBES_V1_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AttoDbgAllocEvent {
    uint64_t allocation_id;
    uint64_t actor_id;       /* 0 if shared immutable pool */
    uint64_t tenant_vm_id;   /* 0 if trusted host actor outside TenantVM */
    uint32_t static_site_id; /* Index into .atto_dbg_meta table */
    uint64_t ptr;            /* Linear address (native/wasm only) */
    uint64_t size_bytes;
} AttoDbgAllocEvent;

/* Read-only observer callbacks registered by an attached native debug agent. */
typedef struct AttoDbgProbeHooks {
    void (*on_alloc)(const AttoDbgAllocEvent *ev, void *user_data);
    void (*on_reclaim)(uint64_t allocation_id, uint32_t drop_site_id, void *user_data);
    void (*on_actor_enter)(uint64_t actor_id, uint64_t tenant_vm_id, void *user_data);
    void (*on_safepoint)(uint32_t pc_site_id, void *user_data);
    void *user_data;
} AttoDbgProbeHooks;

/* Minimal C-ABI runtime probe symbols referenced by `--emit-debug-probes` IR. */
void __atto_dbg_on_alloc(const AttoDbgAllocEvent *ev);
void __atto_dbg_on_reclaim(uint64_t allocation_id, uint32_t drop_site_id);
void __atto_dbg_on_actor_enter(uint64_t actor_id, uint64_t tenant_vm_id);
void __atto_dbg_safepoint(uint32_t pc_site_id);

/* Attach or detach read-only observer hooks (copies the hook struct). */
void __atto_dbg_register_hooks(const AttoDbgProbeHooks *hooks);
void __atto_dbg_clear_hooks(void);

/*
 * Line sites. Every statement of a probed program is guarded by one relaxed
 * load of armed[site]. When the byte is set, the program copies the visible
 * int and bool variables into `values` and calls __atto_dbg_fire_v1.
 *
 * An agent in the same process owns the `armed` bytes: setting one while the
 * program runs arms that line. The agent may hold the calling thread inside
 * __atto_dbg_fire_v1, which pauses only that thread. It gets copies of the
 * values, so it cannot change guest state.
 */
typedef struct AttoDbgFrameV1 {
    const struct AttoDbgFrameV1 *previous; /* caller, or NULL */
    uint32_t function_site;                /* first site of this function */
    uint32_t current_site;                 /* last site reached in it */
} AttoDbgFrameV1;

typedef struct AttoDbgImageV1 {
    uint32_t abi_version;  /* 1 */
    uint32_t site_count;
    uint8_t *armed;        /* site_count bytes, accessed atomically */
    const char *manifest;  /* UTF-8 JSON, format atto-debug-image-v1 */
    uint64_t manifest_len;
} AttoDbgImageV1;

/* Called once, before guest main. */
void __atto_dbg_start_v1(const AttoDbgImageV1 *image);
void __atto_dbg_fire_v1(uint32_t site, const int64_t *values, uint32_t count,
                        const AttoDbgFrameV1 *frame);

#if defined(ATTO_DBG_PROBES_ENABLED) && (ATTO_DBG_PROBES_ENABLED != 0)
#define ATTO_DBG_PROBE_ON_ALLOC(ev_ptr) __atto_dbg_on_alloc((ev_ptr))
#define ATTO_DBG_PROBE_ON_RECLAIM(alloc_id, drop_site_id) \
    __atto_dbg_on_reclaim((alloc_id), (drop_site_id))
#define ATTO_DBG_PROBE_ON_ACTOR_ENTER(actor_id, tenant_vm_id) \
    __atto_dbg_on_actor_enter((actor_id), (tenant_vm_id))
#define ATTO_DBG_PROBE_SAFEPOINT(pc_site_id) __atto_dbg_safepoint((pc_site_id))
#else
#define ATTO_DBG_PROBE_ON_ALLOC(ev_ptr) ((void)0)
#define ATTO_DBG_PROBE_ON_RECLAIM(alloc_id, drop_site_id) ((void)0)
#define ATTO_DBG_PROBE_ON_ACTOR_ENTER(actor_id, tenant_vm_id) ((void)0)
#define ATTO_DBG_PROBE_SAFEPOINT(pc_site_id) ((void)0)
#endif

#ifdef __cplusplus
}
#endif

#endif /* ATTO_DEBUG_PROBES_V1_H */
