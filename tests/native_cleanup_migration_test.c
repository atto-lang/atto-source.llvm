/* Actual trusted logical-frame ABI: two retention kinds survive carrier migration. */
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sched.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"failure:%d %s\n",__LINE__,#x); abort(); } } while (0)
typedef struct {
    OresNativeActorLogicalFramesV1 *pool;
    OresLogicalTurnV1 turn;
    OresLogicalFrameV1 frame;
    OresLogicalFrameObligationV1 tickets[2];
    atomic_uint phase;
    unsigned first;
    uint32_t marker;
} Run;
static void wait_for(Run *r,unsigned phase){while(atomic_load(&r->phase)<phase)sched_yield();}
static void *migrate(void *arg){
    Run *r=arg;OresLogicalTurnV1 sibling;OresLogicalFrameV1 f;uint32_t v=99;
    CHECK(ores_logical_frames_v1_begin(r->pool,7,1,&sibling));
    CHECK(ores_logical_frames_v1_push(r->pool,sibling,&f));
    CHECK(!ores_logical_frames_v1_claim_parked(r->pool,r->turn));
    CHECK(!ores_logical_frames_v1_read(r->pool,r->frame,0,&v,sizeof v)&&v==99);
    CHECK(ores_logical_frames_v1_cancel(r->pool,sibling));
    CHECK(ores_logical_frames_v1_claim_parked(r->pool,r->turn));
    CHECK(ores_logical_frames_v1_read(r->pool,r->frame,0,&v,sizeof v)&&v==r->marker);
    atomic_store(&r->phase,1);wait_for(r,2);
    CHECK(!ores_logical_frames_v1_cancel(r->pool,r->turn));
    CHECK(ores_logical_frames_v1_release(r->pool,r->tickets[r->first]));
    CHECK(!ores_logical_frames_v1_pop(r->pool,r->frame));
    CHECK(!ores_logical_frames_v1_cancel(r->pool,r->turn));
    CHECK(ores_logical_frames_v1_read(r->pool,r->frame,0,&v,sizeof v)&&v==r->marker);
    CHECK(ores_logical_frames_v1_park(r->pool,r->turn));
    atomic_store(&r->phase,3);wait_for(r,4);
    v=99;CHECK(!ores_logical_frames_v1_read(r->pool,r->frame,0,&v,sizeof v)&&v==99);
    CHECK(!ores_logical_frames_v1_release(r->pool,r->tickets[1-r->first]));
    atomic_store(&r->phase,5);return NULL;
}
int main(void){
    OresNativeActorLogicalFramesV1 *pool=ores_logical_frames_v1_open(7,1,2,1,16);CHECK(pool);
    for(unsigned i=0;i<128;++i){
        Run r={.pool=pool,.first=i%2,.marker=123+i};atomic_init(&r.phase,0);
        CHECK(ores_logical_frames_v1_begin(pool,7,1,&r.turn));
        CHECK(ores_logical_frames_v1_push(pool,r.turn,&r.frame));
        CHECK(ores_logical_frames_v1_write(pool,r.frame,0,&r.marker,sizeof r.marker));
        CHECK(ores_logical_frames_v1_retain(pool,r.frame,ORES_LOGICAL_FRAME_PIN_V1,&r.tickets[0]));
        CHECK(ores_logical_frames_v1_retain(pool,r.frame,ORES_LOGICAL_FRAME_CLEANUP_V1,&r.tickets[1]));
        CHECK(ores_logical_frames_v1_park(pool,r.turn));
        CHECK(!ores_logical_frames_v1_release(pool,r.tickets[0]));
        pthread_t thread;CHECK(!pthread_create(&thread,NULL,migrate,&r));wait_for(&r,1);
        uint32_t v=99;CHECK(!ores_logical_frames_v1_read(pool,r.frame,0,&v,sizeof v)&&v==99);
        CHECK(!ores_logical_frames_v1_release(pool,r.tickets[1]));
        CHECK(!ores_logical_frames_v1_claim_parked(pool,r.turn));
        CHECK(!ores_logical_frames_v1_close(pool));
        atomic_store(&r.phase,2);wait_for(&r,3);
        CHECK(ores_logical_frames_v1_claim_parked(pool,r.turn));
        atomic_store(&r.phase,4);wait_for(&r,5);CHECK(!pthread_join(thread,NULL));
        CHECK(!ores_logical_frames_v1_release(pool,r.tickets[r.first]));
        CHECK(!ores_logical_frames_v1_pop(pool,r.frame));
        CHECK(ores_logical_frames_v1_read(pool,r.frame,0,&v,sizeof v)&&v==r.marker);
        CHECK(ores_logical_frames_v1_release(pool,r.tickets[1-r.first]));
        CHECK(ores_logical_frames_v1_pop(pool,r.frame));CHECK(ores_logical_frames_v1_end(pool,r.turn));
        CHECK(!ores_logical_frames_v1_claim_parked(pool,r.turn));
    }
    CHECK(ores_logical_frames_v1_close(pool));
    puts("CLEANUP_MIGRATION_PASS histories=128 handoffs=256 both_release_orders=pass");
}
