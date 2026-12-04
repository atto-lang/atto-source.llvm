/* Actual native aggregate obligation ABI at maximum frame count.
 * Direct link wrapping only; not a process-wide allocation monitor. */
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if(!(x)){fprintf(stderr,"fail %d: %s\n",__LINE__,#x);abort();} } while(0)
#define TURNS 64u
#define DEPTH 256u
static int deny;
void *__real_malloc(size_t);
void *__real_calloc(size_t,size_t);
void *__real_realloc(void*,size_t);
void *__wrap_malloc(size_t n){if(deny)_Exit(97);return __real_malloc(n);}
void *__wrap_calloc(size_t n,size_t z){if(deny)_Exit(97);return __real_calloc(n,z);}
void *__wrap_realloc(void *p,size_t n){if(deny)_Exit(97);return __real_realloc(p,n);}
static OresLogicalTurnV1 turns[TURNS];
static OresLogicalFrameV1 frames[TURNS][DEPTH];
static OresLogicalFrameObligationV1 pins[TURNS][DEPTH],cleanups[TURNS][DEPTH];
static uint64_t value(unsigned t,unsigned d){return UINT64_C(0x1234567800000000)+t*DEPTH+d;}
static void check_value(OresNativeActorLogicalFramesV1 *s,OresLogicalFrameV1 f,uint64_t want){
    uint64_t got=0;CHECK(ores_logical_frames_v1_read(s,f,0,&got,sizeof got));CHECK(got==want);
}
int main(int argc,char **argv){
    if(argc==2){
        deny=1;void *p=NULL;
        if(!strcmp(argv[1],"malloc"))p=malloc(16);
        else if(!strcmp(argv[1],"calloc"))p=calloc(1,16);
        else if(!strcmp(argv[1],"realloc"))p=realloc(NULL,16);
        else return 98;
        return p?99:98;
    }
    CHECK(argc==1);
    OresNativeActorLogicalFramesV1 *s=ores_logical_frames_v1_open(7,1,TURNS,DEPTH,8);
    OresNativeActorLogicalFramesV1 *other=ores_logical_frames_v1_open(7,1,1,1,8);
    CHECK(s&&other);deny=1;
    OresLogicalTurnV1 ot={0},denied={0};
    OresLogicalFrameV1 of={0},fresh={0};
    OresLogicalFrameObligationV1 op={0},oc={0};
    CHECK(ores_logical_frames_v1_begin(other,7,1,&ot));
    CHECK(ores_logical_frames_v1_push(other,ot,&of));
    CHECK(ores_logical_frames_v1_retain(other,of,ORES_LOGICAL_FRAME_PIN_V1,&op));
    CHECK(ores_logical_frames_v1_retain(other,of,ORES_LOGICAL_FRAME_CLEANUP_V1,&oc));
    uint64_t last=0;
    for(unsigned t=0;t<TURNS;++t){
        CHECK(ores_logical_frames_v1_begin(s,7,1,&turns[t]));
        for(unsigned d=0;d<DEPTH;++d){
            CHECK(ores_logical_frames_v1_push(s,turns[t],&frames[t][d]));
            uint64_t v=value(t,d);
            CHECK(ores_logical_frames_v1_write(s,frames[t][d],0,&v,sizeof v));
            CHECK(ores_logical_frames_v1_retain(s,frames[t][d],ORES_LOGICAL_FRAME_PIN_V1,&pins[t][d]));
            CHECK(pins[t][d].ticket>last);last=pins[t][d].ticket;
            CHECK(ores_logical_frames_v1_retain(s,frames[t][d],ORES_LOGICAL_FRAME_CLEANUP_V1,&cleanups[t][d]));
            CHECK(cleanups[t][d].ticket>last);last=cleanups[t][d].ticket;
        }
        CHECK(!ores_logical_frames_v1_push(s,turns[t],&fresh));
        CHECK(!ores_logical_frames_v1_cancel(s,turns[t]));
        CHECK(ores_logical_frames_v1_park(s,turns[t]));
    }
    CHECK(!ores_logical_frames_v1_begin(s,7,1,&denied));
    CHECK(!ores_logical_frames_v1_close(s));
    /* Numerically equal first tickets in distinct domains must not authorize release. */
    CHECK(op.ticket==pins[0][0].ticket && oc.ticket==cleanups[0][0].ticket);
    CHECK(!ores_logical_frames_v1_release(other,pins[0][0]));
    CHECK(!ores_logical_frames_v1_release(other,cleanups[0][0]));
    CHECK(!ores_logical_frames_v1_cancel(other,ot));
    CHECK(ores_logical_frames_v1_release(other,op));
    CHECK(ores_logical_frames_v1_release(other,oc));
    CHECK(ores_logical_frames_v1_cancel(other,ot));
    CHECK(ores_logical_frames_v1_close(other));
    unsigned comparisons=0;
    for(unsigned t=TURNS;t>0;--t){
        unsigned k=t-1;
        CHECK(ores_logical_frames_v1_claim_parked(s,turns[k]));
        CHECK(!ores_logical_frames_v1_cancel(s,turns[k]));
        if(k==0){CHECK(!ores_logical_frames_v1_release(s,op));CHECK(!ores_logical_frames_v1_release(s,oc));}
        for(unsigned d=DEPTH;d>0;--d){
            unsigned j=d-1;
            check_value(s,frames[k][j],value(k,j));++comparisons;
            CHECK(!ores_logical_frames_v1_pop(s,frames[k][j]));
            CHECK(ores_logical_frames_v1_release(s,pins[k][j]));
            CHECK(!ores_logical_frames_v1_release(s,pins[k][j]));
            CHECK(!ores_logical_frames_v1_pop(s,frames[k][j]));
            CHECK(ores_logical_frames_v1_release(s,cleanups[k][j]));
            CHECK(ores_logical_frames_v1_pop(s,frames[k][j]));
        }
        CHECK(ores_logical_frames_v1_end(s,turns[k]));
    }
    CHECK(ores_logical_frames_v1_begin(s,7,1,&denied));
    CHECK(ores_logical_frames_v1_push(s,denied,&fresh));check_value(s,fresh,0);
    CHECK(!ores_logical_frames_v1_release(s,pins[0][0]));
    CHECK(ores_logical_frames_v1_retain(s,fresh,ORES_LOGICAL_FRAME_PIN_V1,&op));
    CHECK(op.ticket>last);
    CHECK(ores_logical_frames_v1_release(s,op));
    CHECK(ores_logical_frames_v1_cancel(s,denied));
    CHECK(ores_logical_frames_v1_close(s));deny=0;
    CHECK(comparisons==TURNS*DEPTH);
    printf("FRAME_OBLIGATION_CAPACITY_PASS frames=%u tickets=%llu comparisons=%u\n",TURNS*DEPTH,(unsigned long long)last,comparisons);
    return 0;
}
