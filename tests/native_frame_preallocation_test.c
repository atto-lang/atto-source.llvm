/* Actual trusted host frame ABI: link-time allocation denial after startup.
 * Counts calls from linked objects, not libc internals or generated guests. */
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"failure:%d %s\n",__LINE__,#x); abort(); } } while (0)
static int deny_alloc;
static unsigned attempts;
void *__real_malloc(size_t);
void *__real_calloc(size_t,size_t);
void *__real_realloc(void*,size_t);
void *__real_aligned_alloc(size_t,size_t);
void *__wrap_malloc(size_t n){if(deny_alloc){++attempts;return NULL;}return __real_malloc(n);}
void *__wrap_calloc(size_t n,size_t s){if(deny_alloc){++attempts;return NULL;}return __real_calloc(n,s);}
void *__wrap_realloc(void *p,size_t n){if(deny_alloc){++attempts;return NULL;}return __real_realloc(p,n);}
void *__wrap_aligned_alloc(size_t a,size_t n){if(deny_alloc){++attempts;return NULL;}return __real_aligned_alloc(a,n);}
enum { TURNS=64, DEPTH=256, BYTES=1024 };
static OresLogicalTurnV1 turns[TURNS];
static OresLogicalFrameV1 frames[TURNS][DEPTH];
static OresLogicalFrameObligationV1 tickets[TURNS][DEPTH][2];
int main(void){
    OresNativeActorLogicalFramesV1 *pool=ores_logical_frames_v1_open(7,1,TURNS,DEPTH,BYTES);CHECK(pool);
    deny_alloc=1;
    void *(*volatile probe)(size_t)=malloc;
    CHECK(probe(8)==NULL&&attempts==1);attempts=0;
    for(unsigned round=0;round<2;++round){
        for(unsigned i=0;i<TURNS;++i){
            CHECK(ores_logical_frames_v1_begin(pool,7,1,&turns[i]));
            for(unsigned j=0;j<DEPTH;++j){
                uint32_t v=99,marker=1+i*DEPTH+j;
                CHECK(ores_logical_frames_v1_push(pool,turns[i],&frames[i][j]));
                CHECK(ores_logical_frames_v1_read(pool,frames[i][j],BYTES-4,&v,4)&&v==0);
                CHECK(ores_logical_frames_v1_write(pool,frames[i][j],BYTES-4,&marker,4));
                CHECK(ores_logical_frames_v1_retain(pool,frames[i][j],ORES_LOGICAL_FRAME_PIN_V1,&tickets[i][j][0]));
                CHECK(ores_logical_frames_v1_retain(pool,frames[i][j],ORES_LOGICAL_FRAME_CLEANUP_V1,&tickets[i][j][1]));
            }
            OresLogicalFrameV1 extra;unsigned char saved[sizeof extra];memset(&extra,0x5a,sizeof extra);memcpy(saved,&extra,sizeof extra);
            CHECK(!ores_logical_frames_v1_push(pool,turns[i],&extra)&&!memcmp(saved,&extra,sizeof extra));
            CHECK(ores_logical_frames_v1_park(pool,turns[i]));
        }
        OresLogicalTurnV1 extra;unsigned char saved[sizeof extra];memset(&extra,0x5a,sizeof extra);memcpy(saved,&extra,sizeof extra);
        CHECK(!ores_logical_frames_v1_begin(pool,7,1,&extra)&&!memcmp(saved,&extra,sizeof extra));
        CHECK(!ores_logical_frames_v1_close(pool));
        for(unsigned k=0;k<TURNS;++k){
            unsigned i=round?k:TURNS-1-k;
            CHECK(ores_logical_frames_v1_claim_parked(pool,turns[i]));
            CHECK(!ores_logical_frames_v1_cancel(pool,turns[i]));
            for(unsigned j=DEPTH;j-->0;){
                uint32_t v=0,marker=1+i*DEPTH+j;unsigned first=(i+j)%2;
                CHECK(ores_logical_frames_v1_read(pool,frames[i][j],BYTES-4,&v,4)&&v==marker);
                CHECK(ores_logical_frames_v1_release(pool,tickets[i][j][first]));
                CHECK(!ores_logical_frames_v1_pop(pool,frames[i][j]));
                CHECK(!ores_logical_frames_v1_release(pool,tickets[i][j][first]));
                CHECK(ores_logical_frames_v1_release(pool,tickets[i][j][1-first]));
                CHECK(ores_logical_frames_v1_pop(pool,frames[i][j]));
            }
            CHECK(ores_logical_frames_v1_end(pool,turns[i]));
            CHECK(!ores_logical_frames_v1_claim_parked(pool,turns[i]));
        }
    }
    CHECK(attempts==0);CHECK(ores_logical_frames_v1_close(pool));CHECK(attempts==0);
    deny_alloc=0;
    puts("FRAME_PREALLOCATION_PASS cycles=2 frames=32768 obligations=65536 allocator_control=1 unexpected_allocations=0");
}
