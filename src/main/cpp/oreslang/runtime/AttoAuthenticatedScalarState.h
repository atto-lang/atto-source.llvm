#ifndef ATTO_AUTHENTICATED_SCALAR_STATE_H
#define ATTO_AUTHENTICATED_SCALAR_STATE_H
#include "oreslang/runtime/OresTaskBoundStateRegion.h"

/* Trusted host substrate only. The caller MUST own a live execution-store
 * reference throughout each call, and maintain physical task/arena lifetime
 * until all tickets drain. A store lookup authenticates a record, not the
 * caller's current scheduler turn. Never expose this ABI or the struct to
 * guest code. The store uses a pthread mutex; not a hard-RT fast path.
 * No raw scalar address or arbitrary callback is returned. */
typedef struct atto_authenticated_scalar_state {
    ores_task_bound_state_region region;
    uint64_t runtime_domain;
    uint64_t actor_owner;
    int64_t count;
    int64_t seed;
    bool ready;
} atto_authenticated_scalar_state;

#define ATTO_AUTH_SCALAR_INIT(RUNTIME, DOMAIN, OWNER, GENERATION) { \
    .region=ORES_TASK_BOUND_STATE_REGION_INIT(DOMAIN, GENERATION), \
    .runtime_domain=(RUNTIME), .actor_owner=(OWNER), .count=0, .seed=7, .ready=true }

static inline bool atto_scalar_bind(
        const atto_authenticated_scalar_state* s,
        OresNativeExecutionContextStore* store,
        OresNativeExecutionHandle handle, OresNativeExecutionId expected,
        ores_state_task_identity* out) {
    if (!s || !store || !out || !s->runtime_domain ||
            expected.runtime_domain != s->runtime_domain || !expected.execution ||
            !ores_native_store_handle_valid(handle) ||
            !ores_state_region_valid(&s->region)) return false;
    OresNativeExecutionContext context;
    if (!ores_native_execution_context_store_get(store, handle, &context) ||
            context.id.runtime_domain != expected.runtime_domain ||
            context.id.execution != expected.execution ||
            context.allocation.kind != ORES_ALLOCATION_DOMAIN_ACTOR ||
            context.allocation.domain != s->region.region_id ||
            context.allocation.owner != s->actor_owner ||
            context.allocation.generation != s->region.generation) return false;
    *out = (ores_state_task_identity){context.id, handle};
    return true;
}

static inline ores_std_sync_result atto_scalar_request(
        atto_authenticated_scalar_state* s, OresNativeExecutionContextStore* store,
        OresNativeExecutionHandle handle, OresNativeExecutionId expected,
        ores_std_access access) {
    ores_state_task_identity identity;
    if (!atto_scalar_bind(s, store, handle, expected, &identity))
        return ores_std_empty(ORES_STD_SYNC_INVALID);
    return ores_state_region_request(&s->region, identity, access);
}

typedef enum atto_scalar_field { ATTO_SCALAR_COUNT, ATTO_SCALAR_SEED, ATTO_SCALAR_READY } atto_scalar_field;
typedef enum atto_scalar_op { ATTO_SCALAR_READ_INT, ATTO_SCALAR_WRITE_INT,
    ATTO_SCALAR_READ_BOOL, ATTO_SCALAR_WRITE_BOOL } atto_scalar_op;
typedef union atto_scalar_value { int64_t integer; bool boolean; } atto_scalar_value;

/* STOP and scalar access use the same region -> gate lock order. The actual
 * read/write, not just an observational permission check, occurs before
 * releasing either lock. Contention returns RETRY without changing output.
 * A running ticket stays physically pinned after STOP but loses access. */
/* Trusted prebound identity; caller owns the live store reference.
 * This helper takes only bounded metadata try-locks, not a store mutex. */
static inline ores_std_sync_code atto_scalar_access_bound(
        atto_authenticated_scalar_state* s, ores_state_task_identity identity,
        ores_std_ticket ticket, atto_scalar_field field, atto_scalar_op op,
        atto_scalar_value* value) {
    if (!s || !value || !ores_state_task_identity_valid(identity) ||
            !ores_state_region_valid(&s->region))
        return ORES_STD_SYNC_INVALID;
    if (!ores_state_region_enter_metadata(&s->region)) return ORES_STD_SYNC_RETRY;
    ores_std_sync_gate* gate = &s->region.gate;
    if (!ores_std_enter_metadata(gate)) {
        ores_state_region_leave_metadata(&s->region);
        return ORES_STD_SYNC_RETRY;
    }
    ores_std_sync_code result = ORES_STD_SYNC_INVALID;
    ores_state_region_binding* binding = ores_state_region_find_binding(&s->region, ticket);
    ores_std_slot* slot = ores_std_find(gate, ticket);
    if (gate->sealed) result = ORES_STD_SYNC_CLOSED;
    else if (!binding || !slot) result = ORES_STD_SYNC_STALE;
    else if (ores_state_task_identity_equal(binding->owner, identity) &&
             slot->state == ORES_STD_RUNNING) {
        if (op == ATTO_SCALAR_READ_INT && field == ATTO_SCALAR_COUNT) {
            value->integer = s->count; result = ORES_STD_SYNC_GRANTED;
        } else if (op == ATTO_SCALAR_READ_INT && field == ATTO_SCALAR_SEED) {
            value->integer = s->seed; result = ORES_STD_SYNC_GRANTED;
        } else if (op == ATTO_SCALAR_READ_BOOL && field == ATTO_SCALAR_READY) {
            value->boolean = s->ready; result = ORES_STD_SYNC_GRANTED;
        } else if (op == ATTO_SCALAR_WRITE_INT && field == ATTO_SCALAR_COUNT &&
                   slot->access == ORES_STD_WRITE) {
            s->count = value->integer; result = ORES_STD_SYNC_GRANTED;
        }
        /* Every other operation, including val writes, fails closed. */
    }
    ores_std_leave_metadata(gate);
    ores_state_region_leave_metadata(&s->region);
    return result;
}
static inline ores_std_sync_code atto_scalar_access(
        atto_authenticated_scalar_state* s, OresNativeExecutionContextStore* store,
        OresNativeExecutionHandle handle, OresNativeExecutionId expected,
        ores_std_ticket ticket, atto_scalar_field field, atto_scalar_op op,
        atto_scalar_value* value) {
    ores_state_task_identity identity;
    if (!value || !atto_scalar_bind(s, store, handle, expected, &identity))
        return ORES_STD_SYNC_INVALID;
    return atto_scalar_access_bound(s, identity, ticket, field, op, value);
}
#endif
