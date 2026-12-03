#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/AttoAuthenticatedScalarState.h"
#include "oreslang/runtime/NativeActorScheduler.h"
#include <stdio.h>
#include <time.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); abort(); } } while (0)

typedef struct {
    OresNativeActorScheduler* scheduler;
    OresNativeActorRef actor;
    OresNativeExecutionContextStore* store;
    atto_authenticated_scalar_state* state;
    atomic_int phase;
} Fixture;

static void wait_phase(Fixture* f, int want) {
    for (unsigned i=0; i<5000; ++i) {
        if (atomic_load(&f->phase)==want) return;
        struct timespec interval={0,1000000};
        nanosleep(&interval,NULL);
    }
    CHECK(false);
}
static void run(void* raw, size_t slot, uint64_t message) {
    Fixture* f=raw;
    CHECK(slot==f->actor.actor_slot && message==42);
    CHECK(ores_native_actor_scheduler_is_current_actor(f->scheduler,f->actor));
    OresNativeExecutionContext actual;
    CHECK(ores_native_actor_scheduler_current_execution_context(f->scheduler,&actual));
    CHECK(actual.allocation.kind==ORES_ALLOCATION_DOMAIN_ACTOR);
    CHECK(actual.allocation.domain==f->actor.scheduler_domain);
    CHECK(actual.allocation.owner==slot && actual.allocation.generation==f->actor.generation);
    OresNativeExecutionHandle handle;
    CHECK(ores_native_execution_context_store_insert(f->store,&actual,&handle));
    ores_state_task_identity owner;
    CHECK(atto_scalar_bind(f->state,f->store,handle,actual.id,&owner));
    /* Acquire the real actor-incarnation lifetime pin before issuing a loan.
     * The host supervisor is responsible for holding it through physical exit. */
    CHECK(ores_native_actor_scheduler_retain_resource(f->scheduler,f->actor));
    ores_std_sync_result request=atto_scalar_request(f->state,f->store,handle,actual.id,ORES_STD_WRITE);
    CHECK(request.code==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_start(&f->state->region,owner,request.ticket)==ORES_STD_SYNC_GRANTED);
    atto_scalar_value value={.integer=42};
    CHECK(atto_scalar_access(f->state,f->store,handle,actual.id,request.ticket,ATTO_SCALAR_COUNT,ATTO_SCALAR_WRITE_INT,&value)==ORES_STD_SYNC_GRANTED);
    atomic_store(&f->phase,1);
    wait_phase(f,2);
    value.integer=99;
    CHECK(atto_scalar_access(f->state,f->store,handle,actual.id,request.ticket,ATTO_SCALAR_COUNT,ATTO_SCALAR_WRITE_INT,&value)==ORES_STD_SYNC_CLOSED);
    CHECK(ores_state_region_quiescent(&f->state->region)==ORES_STD_SYNC_EXECUTING);
    CHECK(ores_state_region_end(&f->state->region,owner,request.ticket)==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_release(&f->state->region,owner,request.ticket).code==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_quiescent(&f->state->region)==ORES_STD_SYNC_GRANTED);
    CHECK(ores_native_execution_context_store_release(f->store,handle));
    atomic_store(&f->phase,3);
    /* Callback physically exits after phase publication. The external host
     * waits for the actual scheduler completion count, not just this flag. */
}
int main(void) {
    Fixture f={0};
    atomic_init(&f.phase,0);
    f.store=ores_native_execution_context_store_open(4);
    CHECK(f.store);
    f.scheduler=ores_native_actor_scheduler_open(1,4,1,run,&f);
    CHECK(f.scheduler);
    f.actor=ores_native_actor_scheduler_spawn(f.scheduler,0);
    CHECK(f.actor.scheduler_domain && f.actor.generation);
    atto_authenticated_scalar_state state=ATTO_AUTH_SCALAR_INIT(f.actor.scheduler_domain,f.actor.scheduler_domain,f.actor.actor_slot,f.actor.generation);
    f.state=&state;
    OresNativeExecutionContext outside;
    CHECK(!ores_native_actor_scheduler_current_execution_context(f.scheduler,&outside));
    CHECK(ores_native_actor_scheduler_send(f.scheduler,f.actor,42));
    wait_phase(&f,1);
    /* Explicit trusted host orchestration, NOT automatic STOP integration. */
    CHECK(ores_state_region_seal(&state.region).code==ORES_STD_SYNC_GRANTED);
    CHECK(ores_native_actor_scheduler_stop_sealed(f.scheduler,f.actor));
    CHECK(!ores_native_actor_scheduler_poll_done(f.scheduler,f.actor));
    CHECK(ores_state_region_quiescent(&state.region)==ORES_STD_SYNC_EXECUTING);
    atomic_store(&f.phase,2);
    wait_phase(&f,3);
    for (unsigned i=0; i<5000 && ores_native_actor_scheduler_completed(f.scheduler)!=1; ++i) {
        struct timespec interval={0,1000000}; nanosleep(&interval,NULL);
    }
    CHECK(ores_native_actor_scheduler_completed(f.scheduler)==1);
    CHECK(!ores_native_actor_scheduler_poll_done(f.scheduler,f.actor));
    CHECK(ores_state_region_quiescent(&state.region)==ORES_STD_SYNC_GRANTED);
    CHECK(state.count==42 && state.seed==7 && state.ready);
    CHECK(ores_native_actor_scheduler_release_resource(f.scheduler,f.actor));
    CHECK(ores_native_actor_scheduler_wait_done(f.scheduler,f.actor));
    CHECK(ores_native_actor_scheduler_poll_done(f.scheduler,f.actor));
    ores_native_actor_scheduler_retire(f.scheduler);
    CHECK(ores_native_actor_scheduler_try_destroy(f.scheduler));
    CHECK(ores_native_execution_context_store_close(f.store));
    puts("SCALAR_SCHEDULER_LIFETIME=PASS");
}
