#ifndef ATTO_SCHEDULED_SCALAR_STATE_H
#define ATTO_SCHEDULED_SCALAR_STATE_H
#include "oreslang/runtime/AttoAuthenticatedScalarState.h"
#include "oreslang/runtime/NativeActorScheduler.h"

/* Trusted host adapter. All admission/start/access commits arbitrate with
 * ordinary STOP, sealed STOP and scheduler retirement on the existing
 * lifecycle mutex. The current physical scheduler context is authenticated
 * before the commit, and the caller retains the execution store reference.
 * No store or other blocking mutex is acquired inside the bounded commit.
 * No automatic queue-drain or arena reclamation is supplied by this adapter.
 * End/release after STOP remain trusted cleanup operations on the region. */
static inline bool atto_scheduled_scalar_bind(
        atto_authenticated_scalar_state* s, OresNativeActorScheduler* scheduler,
        OresNativeActorRef actor, OresNativeExecutionContextStore* store,
        OresNativeExecutionHandle handle, ores_state_task_identity* out) {
    if (!s || !out || actor.scheduler_domain != s->runtime_domain ||
            actor.scheduler_domain != s->region.region_id ||
            actor.actor_slot != s->actor_owner ||
            actor.generation != s->region.generation ||
            !ores_native_actor_scheduler_is_current_actor(scheduler, actor))
        return false;
    OresNativeExecutionContext actual;
    if (!ores_native_actor_scheduler_current_execution_context(scheduler, &actual) ||
            actual.allocation.kind != ORES_ALLOCATION_DOMAIN_ACTOR ||
            actual.allocation.domain != actor.scheduler_domain ||
            actual.allocation.owner != actor.actor_slot ||
            actual.allocation.generation != actor.generation) return false;
    return atto_scalar_bind(s, store, handle, actual.id, out);
}

typedef struct atto_scheduled_scalar_commit {
    atto_authenticated_scalar_state* state;
    ores_state_task_identity identity;
    ores_std_ticket ticket;
    ores_std_access mode;
    atto_scalar_field field;
    atto_scalar_op op;
    atto_scalar_value* value;
    ores_std_sync_result request;
    ores_std_sync_code result;
} atto_scheduled_scalar_commit;

static inline int atto_scheduled_scalar_request_commit(void* raw) {
    atto_scheduled_scalar_commit* c=raw;
    c->request=ores_state_region_request(&c->state->region,c->identity,c->mode);
    return 1; /* scheduler acceptance, not loan success */
}
static inline int atto_scheduled_scalar_start_commit(void* raw) {
    atto_scheduled_scalar_commit* c=raw;
    c->result=ores_state_region_start(&c->state->region,c->identity,c->ticket);
    return 1;
}
static inline int atto_scheduled_scalar_access_commit(void* raw) {
    atto_scheduled_scalar_commit* c=raw;
    c->result=atto_scalar_access_bound(c->state,c->identity,c->ticket,c->field,c->op,c->value);
    return 1;
}

static inline ores_std_sync_result atto_scheduled_scalar_request(
        atto_authenticated_scalar_state* s, OresNativeActorScheduler* scheduler,
        OresNativeActorRef actor, OresNativeExecutionContextStore* store,
        OresNativeExecutionHandle handle, ores_std_access mode) {
    atto_scheduled_scalar_commit c={.state=s,.mode=mode};
    if (!atto_scheduled_scalar_bind(s,scheduler,actor,store,handle,&c.identity))
        return ores_std_empty(ORES_STD_SYNC_INVALID);
    if (!ores_native_actor_scheduler_commit_if_both_live_v1(
            scheduler,actor,actor,atto_scheduled_scalar_request_commit,&c))
        return ores_std_empty(ORES_STD_SYNC_CLOSED);
    return c.request;
}
static inline ores_std_sync_code atto_scheduled_scalar_start(
        atto_authenticated_scalar_state* s, OresNativeActorScheduler* scheduler,
        OresNativeActorRef actor, OresNativeExecutionContextStore* store,
        OresNativeExecutionHandle handle, ores_std_ticket ticket) {
    atto_scheduled_scalar_commit c={.state=s,.ticket=ticket};
    if (!atto_scheduled_scalar_bind(s,scheduler,actor,store,handle,&c.identity))
        return ORES_STD_SYNC_INVALID;
    if (!ores_native_actor_scheduler_commit_if_both_live_v1(
            scheduler,actor,actor,atto_scheduled_scalar_start_commit,&c))
        return ORES_STD_SYNC_CLOSED;
    return c.result;
}
static inline ores_std_sync_code atto_scheduled_scalar_access(
        atto_authenticated_scalar_state* s, OresNativeActorScheduler* scheduler,
        OresNativeActorRef actor, OresNativeExecutionContextStore* store,
        OresNativeExecutionHandle handle, ores_std_ticket ticket,
        atto_scalar_field field, atto_scalar_op op, atto_scalar_value* value) {
    atto_scheduled_scalar_commit c={.state=s,.ticket=ticket,.field=field,.op=op,.value=value};
    if (!value || !atto_scheduled_scalar_bind(s,scheduler,actor,store,handle,&c.identity))
        return ORES_STD_SYNC_INVALID;
    if (!ores_native_actor_scheduler_commit_if_both_live_v1(
            scheduler,actor,actor,atto_scheduled_scalar_access_commit,&c))
        return ORES_STD_SYNC_CLOSED;
    return c.result;
}
#endif
