/*
 * AttoLang Semantic Debugger v1 — Default No-Op / Hookable Runtime Probes.
 *
 * When no debug agent is attached, every probe exits immediately after a single
 * relaxed atomic load (zero heap allocations, zero locks on the fast path).
 * When a read-only observer is registered via `__atto_dbg_register_hooks`, the
 * hook table is copied under a mutex so callers do not need to keep their
 * registration struct alive.
 */
#define _POSIX_C_SOURCE 200809L
#include "debug_probes_v1.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

static atomic_int atto_dbg_hooks_active = 0;
static pthread_mutex_t atto_dbg_hooks_lock = PTHREAD_MUTEX_INITIALIZER;
static AttoDbgProbeHooks atto_dbg_hooks_table = {0};

static int snapshot_hooks(AttoDbgProbeHooks *out) {
    if (atomic_load_explicit(&atto_dbg_hooks_active, memory_order_acquire) == 0) {
        return 0;
    }
    pthread_mutex_lock(&atto_dbg_hooks_lock);
    int active = atomic_load_explicit(&atto_dbg_hooks_active, memory_order_relaxed);
    if (active) {
        *out = atto_dbg_hooks_table;
    }
    pthread_mutex_unlock(&atto_dbg_hooks_lock);
    return active;
}

void __atto_dbg_register_hooks(const AttoDbgProbeHooks *hooks) {
    if (hooks == NULL) {
        __atto_dbg_clear_hooks();
        return;
    }
    pthread_mutex_lock(&atto_dbg_hooks_lock);
    atto_dbg_hooks_table = *hooks;
    atomic_store_explicit(&atto_dbg_hooks_active, 1, memory_order_release);
    pthread_mutex_unlock(&atto_dbg_hooks_lock);
}

void __atto_dbg_clear_hooks(void) {
    pthread_mutex_lock(&atto_dbg_hooks_lock);
    memset(&atto_dbg_hooks_table, 0, sizeof(atto_dbg_hooks_table));
    atomic_store_explicit(&atto_dbg_hooks_active, 0, memory_order_release);
    pthread_mutex_unlock(&atto_dbg_hooks_lock);
}

void __atto_dbg_on_alloc(const AttoDbgAllocEvent *ev) {
    if (ev == NULL) {
        return;
    }
    AttoDbgProbeHooks hooks;
    if (snapshot_hooks(&hooks) && hooks.on_alloc != NULL) {
        hooks.on_alloc(ev, hooks.user_data);
    }
}

void __atto_dbg_on_reclaim(uint64_t allocation_id, uint32_t drop_site_id) {
    AttoDbgProbeHooks hooks;
    if (snapshot_hooks(&hooks) && hooks.on_reclaim != NULL) {
        hooks.on_reclaim(allocation_id, drop_site_id, hooks.user_data);
    }
}

void __atto_dbg_on_actor_enter(uint64_t actor_id, uint64_t tenant_vm_id) {
    AttoDbgProbeHooks hooks;
    if (snapshot_hooks(&hooks) && hooks.on_actor_enter != NULL) {
        hooks.on_actor_enter(actor_id, tenant_vm_id, hooks.user_data);
    }
}

void __atto_dbg_safepoint(uint32_t pc_site_id) {
    AttoDbgProbeHooks hooks;
    if (snapshot_hooks(&hooks) && hooks.on_safepoint != NULL) {
        hooks.on_safepoint(pc_site_id, hooks.user_data);
    }
}

/*
 * Without an agent the line sites stay dormant: nothing ever sets an armed
 * byte. atto-llvm --debug-agent=LIBRARY.a defines ATTO_DBG_EXTERNAL_AGENT and
 * links an agent that provides both functions.
 */
#ifndef ATTO_DBG_EXTERNAL_AGENT
void __atto_dbg_start_v1(const AttoDbgImageV1 *image) { (void)image; }

void __atto_dbg_fire_v1(uint32_t site, const int64_t *values, uint32_t count,
                        const AttoDbgFrameV1 *frame) {
    (void)site;
    (void)values;
    (void)count;
    (void)frame;
}
#endif
