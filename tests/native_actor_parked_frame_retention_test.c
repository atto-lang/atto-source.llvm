/* Actual trusted-host frame ABI. This does not implement guest defer/recover,
 * pin accounting, cancellation cleanup, or scheduler authentication. */
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr,"failure:%d %s\n",__LINE__,#c); abort(); } } while (0)
static int deny;
void *__real_malloc(size_t);
void *__real_calloc(size_t,size_t);
void *__real_realloc(void*,size_t);
void *__wrap_malloc(size_t n) { if(deny) _Exit(97); return __real_malloc(n); }
void *__wrap_calloc(size_t n,size_t s) { if(deny) _Exit(97); return __real_calloc(n,s); }
void *__wrap_realloc(void *p,size_t n) { if(deny) _Exit(97); return __real_realloc(p,n); }

static void fill(unsigned char *bytes,unsigned n,unsigned salt,unsigned depth) {
    for(unsigned i=0;i<n;++i) bytes[i]=(unsigned char)(salt+31u*depth+7u*i);
}
static void verify(OresNativeActorLogicalFramesV1 *s,OresLogicalFrameV1 f,unsigned width,unsigned salt,unsigned depth) {
    unsigned char want[32],got[32];
    fill(want,width,salt,depth);
    CHECK(ores_logical_frames_v1_read(s,f,0,got,width));
    CHECK(memcmp(got,want,width)==0);
}
static void inaccessible(OresNativeActorLogicalFramesV1 *s,OresLogicalFrameV1 f,unsigned width) {
    unsigned char got[32],want[32];
    memset(got,0xa5,sizeof got);memset(want,0xa5,sizeof want);
    CHECK(!ores_logical_frames_v1_read(s,f,0,got,width));
    CHECK(memcmp(got,want,sizeof got)==0);
    CHECK(!ores_logical_frames_v1_write(s,f,0,want,width));
    CHECK(!ores_logical_frames_v1_pop(s,f));
}
int main(int argc,char **argv) {
    if(argc==2) {
        deny=1;
        void *p=NULL;
        if(!strcmp(argv[1],"malloc"))p=malloc(16);
        else if(!strcmp(argv[1],"calloc"))p=calloc(2,8);
        else if(!strcmp(argv[1],"realloc"))p=realloc(NULL,16);
        else return 98;
        return p?99:98;
    }
    CHECK(argc==1);
    unsigned cases=0,retained=0;
    const unsigned widths[]={1,7,16,32};
    for(unsigned depth=1;depth<=4;++depth)for(unsigned wi=0;wi<4;++wi) {
        unsigned width=widths[wi];
        OresNativeActorLogicalFramesV1 *s=ores_logical_frames_v1_open(7,1,2,depth,width);
        CHECK(s);
        deny=1;
        for(unsigned cycle=0;cycle<16;++cycle) {
            OresLogicalTurnV1 a={0},b={0},next={0};
            OresLogicalFrameV1 af[4]={0},bf[4]={0},nf={0};
            unsigned char data[32],zero[32]={0};
            CHECK(ores_logical_frames_v1_begin(s,7,1,&a));
            for(unsigned i=0;i<depth;++i) {
                CHECK(ores_logical_frames_v1_push(s,a,&af[i]));
                fill(data,width,cycle+11,i);
                CHECK(ores_logical_frames_v1_write(s,af[i],0,data,width));
            }
            CHECK(!ores_logical_frames_v1_push(s,a,&nf));
            CHECK(ores_logical_frames_v1_park(s,a));
            CHECK(!ores_logical_frames_v1_cancel(s,a));
            CHECK(!ores_logical_frames_v1_end(s,a));
            CHECK(!ores_logical_frames_v1_close(s));
            CHECK(ores_logical_frames_v1_begin(s,7,1,&b));
            CHECK(a.slot!=b.slot);
            for(unsigned i=0;i<depth;++i) {
                inaccessible(s,af[i],width);
                CHECK(ores_logical_frames_v1_push(s,b,&bf[i]));
                fill(data,width,cycle+129,i);
                CHECK(ores_logical_frames_v1_write(s,bf[i],0,data,width));
            }
            CHECK(!ores_logical_frames_v1_claim_parked(s,a));
            CHECK(ores_logical_frames_v1_park(s,b));
            CHECK(!ores_logical_frames_v1_begin(s,7,1,&next));
            CHECK(ores_logical_frames_v1_claim_parked(s,a));
            CHECK(!ores_logical_frames_v1_claim_parked(s,b));
            for(unsigned i=0;i<depth;++i) {
                verify(s,af[i],width,cycle+11,i);
                inaccessible(s,bf[i],width);
                ++retained;
            }
            for(unsigned i=depth;i>0;--i) CHECK(ores_logical_frames_v1_pop(s,af[i-1]));
            CHECK(ores_logical_frames_v1_end(s,a));
            CHECK(ores_logical_frames_v1_begin(s,7,1,&next));
            CHECK(next.slot==a.slot && next.generation>a.generation);
            CHECK(ores_logical_frames_v1_push(s,next,&nf));
            inaccessible(s,af[0],width);
            memset(data,0xa5,sizeof data);
            CHECK(ores_logical_frames_v1_read(s,nf,0,data,width));
            CHECK(memcmp(data,zero,width)==0);
            CHECK(ores_logical_frames_v1_pop(s,nf));
            CHECK(ores_logical_frames_v1_end(s,next));
            CHECK(ores_logical_frames_v1_claim_parked(s,b));
            for(unsigned i=0;i<depth;++i) {
                verify(s,bf[i],width,cycle+129,i);
                ++retained;
            }
            CHECK(ores_logical_frames_v1_cancel(s,b));
            CHECK(!ores_logical_frames_v1_claim_parked(s,b));
            for(unsigned i=0;i<depth;++i) inaccessible(s,bf[i],width);
            ++cases;
        }
        CHECK(ores_logical_frames_v1_close(s));
        deny=0;
    }
    CHECK(cases==256 && retained==1280);
    printf("PARKED_FRAME_RETENTION_PASS cases=%u retained=%u\n",cases,retained);
    return 0;
}
