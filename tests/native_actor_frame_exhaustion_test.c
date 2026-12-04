/* White-box injection at counter boundaries, using the production C translation
 * unit. No exported test hooks. Seed counters only with exclusive ownership. */
#include "oreslang/runtime/NativeActorLogicalFramesV1.c"
#include <stdio.h>
#include <sched.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"failure:%d %s\n",__LINE__,#x); abort(); } } while (0)
static void exhaustion(void) {
    OresNativeActorLogicalFramesV1 *s=ores_logical_frames_v1_open(7,1,2,2,16);
    CHECK(s);
    s->turns[0].generation=UINT64_MAX-1;
    s->frame_generations[0]=UINT64_MAX-1;
    s->next_ticket=UINT64_MAX-1;
    OresLogicalTurnV1 t={0},next={0};
    OresLogicalFrameV1 f={0},out={0};
    OresLogicalFrameObligationV1 pin={0},denied={0};
    CHECK(ores_logical_frames_v1_begin(s,7,1,&t));
    CHECK(t.slot==0&&t.generation==UINT64_MAX);
    CHECK(ores_logical_frames_v1_push(s,t,&f));
    CHECK(f.generation==UINT64_MAX);
    uint32_t value=42,v=0;
    CHECK(ores_logical_frames_v1_write(s,f,0,&value,sizeof value));
    CHECK(ores_logical_frames_v1_retain(s,f,ORES_LOGICAL_FRAME_PIN_V1,&pin));
    CHECK(pin.ticket==UINT64_MAX-1&&s->next_ticket==UINT64_MAX);
    denied.ticket=123;
    CHECK(!ores_logical_frames_v1_retain(s,f,ORES_LOGICAL_FRAME_CLEANUP_V1,&denied));
    CHECK(denied.ticket==123&&s->next_ticket==UINT64_MAX);
    CHECK(!ores_logical_frames_v1_cancel(s,t));
    CHECK(ores_logical_frames_v1_read(s,f,0,&v,sizeof v)&&v==42);
    CHECK(ores_logical_frames_v1_release(s,pin));
    CHECK(!ores_logical_frames_v1_release(s,pin));
    CHECK(ores_logical_frames_v1_pop(s,f));
    out.generation=123;
    CHECK(!ores_logical_frames_v1_push(s,t,&out));
    CHECK(out.generation==123&&s->turns[0].depth==0);
    CHECK(ores_logical_frames_v1_end(s,t));
    CHECK(ores_logical_frames_v1_begin(s,7,1,&next));
    CHECK(next.slot==1);
    CHECK(ores_logical_frames_v1_push(s,next,&out));
    CHECK(!ores_logical_frames_v1_retain(s,out,ORES_LOGICAL_FRAME_PIN_V1,&denied));
    CHECK(!ores_logical_frames_v1_release(s,pin));
    CHECK(ores_logical_frames_v1_cancel(s,next));
    CHECK(ores_logical_frames_v1_close(s));
    atomic_store_explicit(&next_domain,UINT64_MAX-1,memory_order_relaxed);
    s=ores_logical_frames_v1_open(7,1,1,1,16);
    CHECK(s&&s->domain==UINT64_MAX-1);
    CHECK(!ores_logical_frames_v1_open(7,1,1,1,16));
    CHECK(atomic_load_explicit(&next_domain,memory_order_relaxed)==UINT64_MAX);
    CHECK(ores_logical_frames_v1_close(s));
    CHECK(!ores_logical_frames_v1_open(7,1,1,1,16));
}
typedef struct {
    OresNativeActorLogicalFramesV1 *s;
    OresLogicalTurnV1 turn;
    OresLogicalFrameV1 frame;
    OresLogicalFrameObligationV1 pin,cleanup;
    atomic_uint ready,go,attempted,loser_done,winners;
} Race;
static void *claim(void *opaque) {
    Race *r=opaque;
    atomic_fetch_add(&r->ready,1);
    while(!atomic_load(&r->go))sched_yield();
    int won=ores_logical_frames_v1_claim_parked(r->s,r->turn);
    atomic_fetch_add(&r->attempted,1);
    if(won) {
        atomic_fetch_add(&r->winners,1);
        while(atomic_load(&r->attempted)!=2||!atomic_load(&r->loser_done))sched_yield();
        uint32_t v=0;
        CHECK(ores_logical_frames_v1_read(r->s,r->frame,0,&v,sizeof v)&&v==42);
        CHECK(!ores_logical_frames_v1_cancel(r->s,r->turn));
        CHECK(ores_logical_frames_v1_release(r->s,r->pin));
        CHECK(!ores_logical_frames_v1_pop(r->s,r->frame));
        CHECK(ores_logical_frames_v1_release(r->s,r->cleanup));
        CHECK(ores_logical_frames_v1_cancel(r->s,r->turn));
    } else {
        uint32_t v=123;
        CHECK(!ores_logical_frames_v1_release(r->s,r->pin));
        CHECK(!ores_logical_frames_v1_release(r->s,r->cleanup));
        CHECK(!ores_logical_frames_v1_cancel(r->s,r->turn));
        CHECK(!ores_logical_frames_v1_read(r->s,r->frame,0,&v,sizeof v)&&v==123);
        atomic_store(&r->loser_done,1);
    }
    return NULL;
}
static void claim_races(void) {
    OresNativeActorLogicalFramesV1 *s=ores_logical_frames_v1_open(7,1,1,1,16);
    CHECK(s);
    for(unsigned i=0;i<256;++i) {
        Race r={.s=s};
        atomic_init(&r.ready,0);atomic_init(&r.go,0);atomic_init(&r.attempted,0);
        atomic_init(&r.loser_done,0);atomic_init(&r.winners,0);
        uint32_t v=42;
        CHECK(ores_logical_frames_v1_begin(s,7,1,&r.turn));
        CHECK(ores_logical_frames_v1_push(s,r.turn,&r.frame));
        CHECK(ores_logical_frames_v1_write(s,r.frame,0,&v,sizeof v));
        CHECK(ores_logical_frames_v1_retain(s,r.frame,ORES_LOGICAL_FRAME_PIN_V1,&r.pin));
        CHECK(ores_logical_frames_v1_retain(s,r.frame,ORES_LOGICAL_FRAME_CLEANUP_V1,&r.cleanup));
        CHECK(ores_logical_frames_v1_park(s,r.turn));
        pthread_t a,b;
        CHECK(!pthread_create(&a,NULL,claim,&r));CHECK(!pthread_create(&b,NULL,claim,&r));
        while(atomic_load(&r.ready)!=2)sched_yield();
        atomic_store(&r.go,1);
        CHECK(!pthread_join(a,NULL));CHECK(!pthread_join(b,NULL));
        CHECK(atomic_load(&r.winners)==1);
        CHECK(!ores_logical_frames_v1_claim_parked(s,r.turn));
        CHECK(!ores_logical_frames_v1_release(s,r.pin));
    }
    CHECK(ores_logical_frames_v1_close(s));
}
int main(void) {
    claim_races();exhaustion();
    puts("FRAME_EXHAUSTION_CLAIM_PASS races=256 domains=1 turns=1 frames=1 tickets=1");
    return 0;
}
