#include "oreslang/runtime/NativeActorScheduler.h"
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#define CHECK(x) do { if (!(x)) abort(); } while (0)
static OresNativeActorScheduler* orphan;
static unsigned calls;
static void message(void* ctx,size_t actor,uint64_t value) {
    OresNativeActorScheduler** scheduler=ctx;
    CHECK(actor==0 && value==42);
    CHECK(ores_native_actor_scheduler_is_current_carrier(*scheduler));
    ++calls;
}
static void retire_after_turn(void* raw) {
    OresNativeActorScheduler* s=raw;
    CHECK(!ores_native_actor_scheduler_is_current_carrier(s));
    CHECK(!ores_native_actor_scheduler_run_on_caller(s,NULL,NULL));
    ores_native_actor_scheduler_retire(s);
}
static OresNativeActorScheduler* open_scheduler(OresNativeActorScheduler** context) {
    const OresNativeActorSchedulerOptions options={
        .actor_count=1,.per_actor_capacity=1,.workers=1,
        .on_message=message,.ctx=context,
        .lock_protocol=ORES_NATIVE_SCHEDULER_LOCK_THROUGHPUT
    };
    return ores_native_actor_scheduler_open_on_caller(&options);
}
static void* open_orphan(void* unused) {
    (void)unused;
    orphan=open_scheduler(&orphan);
    CHECK(orphan!=NULL);
    return NULL;
}
static void* foreign(void* raw) {
    OresNativeActorScheduler* s=raw;
    CHECK(!ores_native_actor_scheduler_run_on_caller(s,NULL,NULL));
    return NULL;
}
int main(void) {
    OresNativeActorScheduler* s=NULL;
    s=open_scheduler(&s); CHECK(s!=NULL);
    OresNativeActorRef actor=ores_native_actor_scheduler_spawn(s,0);
    CHECK(actor.scheduler_domain!=0);
    CHECK(ores_native_actor_scheduler_send(s,actor,42));
    pthread_t thread;
    CHECK(!pthread_create(&thread,NULL,foreign,s));
    CHECK(!pthread_join(thread,NULL));
    CHECK(ores_native_actor_scheduler_run_on_caller(s,retire_after_turn,s));
    CHECK(calls==1 && ores_native_actor_scheduler_completed(s)==1);
    CHECK(ores_native_actor_scheduler_started_carriers(s)==0);
    CHECK(!ores_native_actor_scheduler_run_on_caller(s,NULL,NULL));
    CHECK(ores_native_actor_scheduler_try_destroy(s));
    /* Retire an empty orphan from a host thread. A replacement must not be
     * able to claim its one-shot driver even if the OS recycles thread IDs.
     * No accepted work is abandoned and no guest callback is attempted. */
    CHECK(!pthread_create(&thread,NULL,open_orphan,NULL));
    CHECK(!pthread_join(thread,NULL));
    ores_native_actor_scheduler_retire(orphan);
    for(unsigned i=0;i<64;i++) {
        CHECK(!pthread_create(&thread,NULL,foreign,orphan));
        CHECK(!pthread_join(thread,NULL));
    }
    CHECK(ores_native_actor_scheduler_try_destroy(orphan));
    puts("NATIVE_CALLER_OWNER_PASS original caller and 64 replacement denials");
}
