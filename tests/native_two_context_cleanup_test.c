/* Exercise the actual trusted logical-frame ABI, not a compiler guest. */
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
    OresLogicalTurnV1 turns[2];
    OresLogicalFrameV1 frames[2][2];
    OresLogicalFrameObligationV1 tickets[2];
    atomic_uint ready, checked, retired;
} Race;
typedef struct { Race *r; unsigned id; } Arg;
static void wait_for(atomic_uint *n,unsigned target){while(atomic_load(n)<target)sched_yield();}
static void *worker(void *opaque){
    Arg *a=opaque;Race *r=a->r;unsigned i=a->id,j=1-i;
    uint32_t marker=100+i,v=0;
    CHECK(ores_logical_frames_v1_begin(r->pool,7,1,&r->turns[i]));
    CHECK(ores_logical_frames_v1_push(r->pool,r->turns[i],&r->frames[i][0]));
    CHECK(ores_logical_frames_v1_push(r->pool,r->turns[i],&r->frames[i][1]));
    CHECK(ores_logical_frames_v1_write(r->pool,r->frames[i][0],0,&marker,sizeof marker));
    CHECK(ores_logical_frames_v1_write(r->pool,r->frames[i][1],0,&marker,sizeof marker));
    CHECK(ores_logical_frames_v1_retain(r->pool,r->frames[i][0],ORES_LOGICAL_FRAME_CLEANUP_V1,&r->tickets[i]));
    atomic_fetch_add(&r->ready,1);wait_for(&r->ready,2);
    CHECK(r->turns[i].slot!=r->turns[j].slot);
    CHECK(!ores_logical_frames_v1_close(r->pool));
    CHECK(!ores_logical_frames_v1_cancel(r->pool,r->turns[j]));
    CHECK(!ores_logical_frames_v1_release(r->pool,r->tickets[j]));
    v=999;CHECK(!ores_logical_frames_v1_read(r->pool,r->frames[j][0],0,&v,sizeof v)&&v==999);
    CHECK(!ores_logical_frames_v1_cancel(r->pool,r->turns[i]));
    for(unsigned k=0;k<2;++k){CHECK(ores_logical_frames_v1_read(r->pool,r->frames[i][k],0,&v,sizeof v)&&v==marker);}
    atomic_fetch_add(&r->checked,1);wait_for(&r->checked,2);
    if(i==0){
        CHECK(ores_logical_frames_v1_release(r->pool,r->tickets[i]));
        CHECK(ores_logical_frames_v1_cancel(r->pool,r->turns[i]));
        atomic_store(&r->retired,1);
    }else{
        wait_for(&r->retired,1);
        CHECK(!ores_logical_frames_v1_cancel(r->pool,r->turns[i]));
        for(unsigned k=0;k<2;++k){CHECK(ores_logical_frames_v1_read(r->pool,r->frames[i][k],0,&v,sizeof v)&&v==marker);}
        CHECK(ores_logical_frames_v1_release(r->pool,r->tickets[i]));
        CHECK(ores_logical_frames_v1_cancel(r->pool,r->turns[i]));
    }
    return NULL;
}
int main(void){
    OresNativeActorLogicalFramesV1 *pool=ores_logical_frames_v1_open(7,1,2,2,16);CHECK(pool);
    for(unsigned k=0;k<128;++k){
        Race r={.pool=pool};atomic_init(&r.ready,0);atomic_init(&r.checked,0);atomic_init(&r.retired,0);
        Arg args[2]={{&r,0},{&r,1}};pthread_t t[2];
        for(unsigned i=0;i<2;++i)CHECK(!pthread_create(&t[i],NULL,worker,&args[i]));
        for(unsigned i=0;i<2;++i)CHECK(!pthread_join(t[i],NULL));
        OresLogicalTurnV1 fresh={0};OresLogicalFrameV1 f={0};uint32_t v=999;
        CHECK(ores_logical_frames_v1_begin(pool,7,1,&fresh));
        CHECK(ores_logical_frames_v1_push(pool,fresh,&f));
        CHECK(ores_logical_frames_v1_read(pool,f,0,&v,sizeof v)&&v==0);
        CHECK(!ores_logical_frames_v1_release(pool,r.tickets[0]));
        CHECK(!ores_logical_frames_v1_release(pool,r.tickets[1]));
        CHECK(ores_logical_frames_v1_cancel(pool,fresh));
    }
    CHECK(ores_logical_frames_v1_close(pool));
    puts("TWO_CONTEXT_CLEANUP_PASS histories=128 carriers=256 outer_retention=pass sibling_isolation=pass stale_tickets=pass");
}
