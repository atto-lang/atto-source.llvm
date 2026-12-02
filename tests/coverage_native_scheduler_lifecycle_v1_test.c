#include "oreslang/runtime/NativeActorScheduler.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#define CHECK(x) do { if (!(x)) abort(); } while (0)
static void run(void* p, size_t actor, uint64_t msg) {
    (void)actor; (void)msg; atomic_fetch_add((atomic_uint*)p,1);
}
typedef struct { atomic_uint calls, notices; } ReuseState;
static void run_reuse(void* p, size_t actor, uint64_t msg) {
    ReuseState* st=p;
    CHECK(actor==1 && msg==7);
    atomic_fetch_add(&st->calls,1);
}
static void on_terminal(void* p, size_t actor, OresNativeActorTerminalFailure failure) {
    ReuseState* st=p;
    CHECK(actor==0 && failure.child.actor_slot==1 && failure.kind==ORES_NATIVE_CONTROL_STOPPED);
    CHECK(failure.correlation==failure.child.generation);
    atomic_fetch_add(&st->notices,1);
}
static void reuse_test(const uint8_t map[32], const uint8_t session[32]) {
    enum { REUSES=128 };
    ReuseState state={0};
    OresNativeActorScheduler* s=ores_native_actor_scheduler_open_typed_control(
        2,4,2,run_reuse,NULL,on_terminal,&state);
    CHECK(s && ores_native_actor_scheduler_coverage_configure_v1(s,REUSES+1,map,session));
    OresNativeActorRef root=ores_native_actor_scheduler_spawn(s,0), stale={0};
    CHECK(root.generation);
    for (unsigned n=0;n<REUSES;++n) {
        OresNativeActorRef child=ores_native_actor_scheduler_spawn(s,1);
        CHECK(child.generation==(uint64_t)n+1 && child.scheduler_domain==root.scheduler_domain);
        CHECK(ores_native_actor_scheduler_bind_supervisor(s,root,child));
        if (n) {
            CHECK(!ores_native_actor_scheduler_send(s,stale,7));
            CHECK(!ores_native_actor_scheduler_stop(s,stale));
            CHECK(!ores_native_actor_scheduler_reclaim_supervised_leaf_v1(s,stale));
        }
        CHECK(ores_native_actor_scheduler_send(s,child,7));
        CHECK(ores_native_actor_scheduler_stop(s,child));
        CHECK(ores_native_actor_scheduler_wait_done(s,child));
        CHECK(!ores_native_actor_scheduler_reclaim_supervised_leaf_v1(s,child));
        OresNativeActorTerminalFailure notice={.kind=ORES_NATIVE_CONTROL_STOPPED,
            .child=child,.correlation=child.generation};
        CHECK(ores_native_actor_scheduler_publish_failure(s,root,notice));
        CHECK(ores_native_actor_scheduler_drain(s));
        CHECK(ores_native_actor_scheduler_reclaim_supervised_leaf_v1(s,child));
        CHECK(atomic_load(&state.calls)==n+1 && atomic_load(&state.notices)==n+1);
        stale=child;
    }
    CHECK(!ores_native_actor_scheduler_spawn(s,1).generation); /* lifetime, not live-slot cap */
    OresCoverageLifecycleReportV1 out={.domain=99};
    CHECK(!ores_native_actor_scheduler_coverage_publish_v1(s,&out) && out.domain==99);
    ores_native_actor_scheduler_retire(s);
    CHECK(ores_native_actor_scheduler_drain(s));
    CHECK(ores_native_actor_scheduler_coverage_publish_v1(s,&out)==ORES_COVERAGE_COMPLETE_V1);
    CHECK(out.admitted==REUSES+1 && out.accepted==REUSES && out.processed==REUSES && out.abandoned==0);
    CHECK(ores_native_actor_scheduler_try_destroy(s));
}
int main(void) {
    atomic_uint calls=0;
    const uint8_t map[32]={1}, session[32]={2};
    OresNativeActorScheduler* s=ores_native_actor_scheduler_open(3,4,2,run,&calls);
    CHECK(s);
    CHECK(ores_native_actor_scheduler_coverage_configure_v1(s,2,map,session));
    CHECK(!ores_native_actor_scheduler_coverage_configure_v1(s,2,map,session));
    OresNativeActorRef a=ores_native_actor_scheduler_spawn(s,0);
    OresNativeActorRef b=ores_native_actor_scheduler_spawn_ready(s,1);
    CHECK(a.generation && b.generation);
    CHECK(!ores_native_actor_scheduler_spawn(s,2).generation);
    CHECK(ores_native_actor_scheduler_send(s,a,1));
    CHECK(ores_native_actor_scheduler_send(s,b,2));
    CHECK(ores_native_actor_scheduler_retain_resource(s,b));
    CHECK(ores_native_actor_scheduler_coverage_freeze_v1(s));
    CHECK(ores_native_actor_scheduler_stop(s,a));
    CHECK(ores_native_actor_scheduler_stop(s,b));
    CHECK(ores_native_actor_scheduler_wait_done(s,a));
    OresCoverageLifecycleReportV1 out={.domain=99};
    CHECK(!ores_native_actor_scheduler_coverage_publish_v1(s,&out) && out.domain==99);
    CHECK(!ores_native_actor_scheduler_poll_done(s,b));
    CHECK(ores_native_actor_scheduler_release_resource(s,b));
    CHECK(ores_native_actor_scheduler_wait_done(s,b));
    CHECK(ores_native_actor_scheduler_coverage_snapshot_v1(s,&out)==ORES_COVERAGE_COMPLETE_V1);
    CHECK(out.admitted==2 && out.accepted==2 && out.processed==2 && out.abandoned==0 && atomic_load(&calls)==2);
    CHECK(out.domain==a.scheduler_domain && !memcmp(out.map,map,32) && !memcmp(out.session,session,32));
    CHECK(ores_native_actor_scheduler_coverage_publish_v1(s,&out)==ORES_COVERAGE_COMPLETE_V1);
    out.domain=99;
    CHECK(!ores_native_actor_scheduler_coverage_publish_v1(s,&out) && out.domain==99);
    CHECK(ores_native_actor_scheduler_coverage_snapshot_v1(s,&out)==ORES_COVERAGE_COMPLETE_V1);
    ores_native_actor_scheduler_retire(s);
    CHECK(ores_native_actor_scheduler_try_destroy(s));
    s=ores_native_actor_scheduler_open(1,2,1,run,&calls);
    CHECK(s && ores_native_actor_scheduler_spawn(s,0).generation);
    CHECK(!ores_native_actor_scheduler_coverage_configure_v1(s,1,map,session));
    ores_native_actor_scheduler_retire(s);
    CHECK(ores_native_actor_scheduler_drain(s));
    CHECK(ores_native_actor_scheduler_try_destroy(s));
    reuse_test(map,session);
    puts("LLVM native scheduler coverage lifecycle host test passed; 128 real slot reuses");
}
