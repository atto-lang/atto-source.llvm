/* Trusted host frame retirement fencing. No compiler or destructor semantics. */
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#define CHECK(x) do { if(!(x)){fprintf(stderr,"fail %d: %s\n",__LINE__,#x);abort();} } while(0)
static void expect_value(OresNativeActorLogicalFramesV1 *s,OresLogicalFrameV1 f,uint32_t expected){
    uint32_t value=0;CHECK(ores_logical_frames_v1_read(s,f,0,&value,sizeof value));CHECK(value==expected);
}
typedef struct {
    OresNativeActorLogicalFramesV1 *s;
    OresLogicalTurnV1 t;
    OresLogicalFrameV1 f;
    OresLogicalFrameObligationV1 pin,cleanup;
} Handoff;
static void *handoff(void *opaque){
    Handoff *x=opaque;
    CHECK(!ores_logical_frames_v1_release(x->s,x->pin));
    CHECK(ores_logical_frames_v1_claim_parked(x->s,x->t));
    expect_value(x->s,x->f,42);
    CHECK(!ores_logical_frames_v1_cancel(x->s,x->t));
    CHECK(ores_logical_frames_v1_release(x->s,x->pin));
    CHECK(!ores_logical_frames_v1_pop(x->s,x->f));
    CHECK(ores_logical_frames_v1_release(x->s,x->cleanup));
    CHECK(!ores_logical_frames_v1_release(x->s,x->cleanup));
    CHECK(ores_logical_frames_v1_pop(x->s,x->f));
    CHECK(ores_logical_frames_v1_end(x->s,x->t));
    return NULL;
}
int main(void){
    unsigned cases=0;
    for(unsigned depth=1;depth<=4;++depth)for(unsigned d=0;d<depth;++d)for(unsigned cycle=0;cycle<32;++cycle){
        OresNativeActorLogicalFramesV1 *s=ores_logical_frames_v1_open(7,1,2,depth,16);
        CHECK(s);
        OresLogicalTurnV1 t={0};
        OresLogicalFrameV1 f[4]={0},fresh={0};
        OresLogicalFrameObligationV1 pin={0},cleanup={0},again={0},denied={0};
        CHECK(ores_logical_frames_v1_begin(s,7,1,&t));
        for(unsigned i=0;i<depth;++i){
            uint32_t v=cycle+100+i;
            CHECK(ores_logical_frames_v1_push(s,t,&f[i]));
            CHECK(ores_logical_frames_v1_write(s,f[i],0,&v,sizeof v));
        }
        CHECK(ores_logical_frames_v1_retain(s,f[d],ORES_LOGICAL_FRAME_PIN_V1,&pin));
        CHECK(ores_logical_frames_v1_retain(s,f[d],ORES_LOGICAL_FRAME_CLEANUP_V1,&cleanup));
        CHECK(pin.ticket && cleanup.ticket && pin.ticket!=cleanup.ticket);
        denied.ticket=123;
        CHECK(!ores_logical_frames_v1_retain(s,f[d],ORES_LOGICAL_FRAME_PIN_V1,&denied));
        CHECK(denied.ticket==123);
        CHECK(!ores_logical_frames_v1_retain(s,f[d],(OresLogicalFrameObligationKindV1)0,&denied));
        CHECK(!ores_logical_frames_v1_cancel(s,t));
        for(unsigned i=0;i<depth;++i)expect_value(s,f[i],cycle+100+i);
        OresLogicalFrameObligationV1 wrong=pin;wrong.kind=ORES_LOGICAL_FRAME_CLEANUP_V1;
        CHECK(!ores_logical_frames_v1_release(s,wrong));
        wrong=pin;wrong.ticket=cleanup.ticket;
        CHECK(!ores_logical_frames_v1_release(s,wrong));
        if(depth>1){wrong=pin;wrong.frame=f[(d+1)%depth];CHECK(!ores_logical_frames_v1_release(s,wrong));}
        CHECK(ores_logical_frames_v1_park(s,t));
        CHECK(!ores_logical_frames_v1_release(s,pin));
        CHECK(!ores_logical_frames_v1_retain(s,f[d],ORES_LOGICAL_FRAME_PIN_V1,&denied));
        CHECK(ores_logical_frames_v1_claim_parked(s,t));
        CHECK(ores_logical_frames_v1_release(s,pin));
        CHECK(!ores_logical_frames_v1_release(s,pin));
        CHECK(ores_logical_frames_v1_retain(s,f[d],ORES_LOGICAL_FRAME_PIN_V1,&again));
        CHECK(again.ticket!=pin.ticket);
        CHECK(!ores_logical_frames_v1_release(s,pin));
        CHECK(!ores_logical_frames_v1_cancel(s,t));
        CHECK(ores_logical_frames_v1_release(s,again));
        CHECK(!ores_logical_frames_v1_cancel(s,t));
        for(unsigned i=depth;i>d+1;--i)CHECK(ores_logical_frames_v1_pop(s,f[i-1]));
        CHECK(!ores_logical_frames_v1_pop(s,f[d]));
        expect_value(s,f[d],cycle+100+d);
        CHECK(ores_logical_frames_v1_release(s,cleanup));
        CHECK(!ores_logical_frames_v1_release(s,cleanup));
        CHECK(ores_logical_frames_v1_pop(s,f[d]));
        CHECK(ores_logical_frames_v1_push(s,t,&fresh));
        expect_value(s,fresh,0);
        CHECK(!ores_logical_frames_v1_release(s,cleanup));
        CHECK(ores_logical_frames_v1_cancel(s,t));
        CHECK(ores_logical_frames_v1_close(s));
        ++cases;
    }
    for(unsigned i=0;i<100;++i){
        Handoff x={0};x.s=ores_logical_frames_v1_open(7,1,1,1,16);
        CHECK(x.s);uint32_t value=42;
        CHECK(ores_logical_frames_v1_begin(x.s,7,1,&x.t));
        CHECK(ores_logical_frames_v1_push(x.s,x.t,&x.f));
        CHECK(ores_logical_frames_v1_write(x.s,x.f,0,&value,sizeof value));
        CHECK(ores_logical_frames_v1_retain(x.s,x.f,ORES_LOGICAL_FRAME_PIN_V1,&x.pin));
        CHECK(ores_logical_frames_v1_retain(x.s,x.f,ORES_LOGICAL_FRAME_CLEANUP_V1,&x.cleanup));
        CHECK(ores_logical_frames_v1_park(x.s,x.t));
        pthread_t other;CHECK(!pthread_create(&other,NULL,handoff,&x));
        CHECK(!pthread_join(other,NULL));
        CHECK(ores_logical_frames_v1_close(x.s));
    }
    CHECK(cases==320);
    printf("FRAME_OBLIGATIONS_PASS cases=%u handoffs=100\n",cases);
    return 0;
}
