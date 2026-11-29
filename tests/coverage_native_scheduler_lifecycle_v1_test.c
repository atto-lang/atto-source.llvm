#include "oreslang/runtime/NativeActorScheduler.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#define CHECK(x) do { if (!(x)) abort(); } while (0)
static void run(void* p, size_t actor, uint64_t msg) {
    (void)actor; (void)msg; atomic_fetch_add((atomic_uint*)p,1);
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
    puts("LLVM native scheduler coverage lifecycle host test passed");
}
