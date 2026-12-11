/* Real host frame ABI, not compiled recover/borrow semantics. */
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failure line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#ifdef DENY_ALLOC
static int armed;
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void *__wrap_malloc(size_t n) { if (armed) _Exit(97); return __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t z) { if (armed) _Exit(97); return __real_calloc(n,z); }
void *__wrap_realloc(void *p, size_t n) { if (armed) _Exit(97); return __real_realloc(p,n); }
#endif
static void expect_value(OresNativeActorLogicalFramesV1 *s, OresLogicalFrameV1 f, uint64_t expected) {
    uint64_t v = UINT64_MAX;
    CHECK(ores_logical_frames_v1_read(s,f,0,&v,sizeof v));
    CHECK(v == expected);
}
static void expect_denied(OresNativeActorLogicalFramesV1 *s, OresLogicalFrameV1 f) {
    uint64_t v = UINT64_MAX;
    CHECK(!ores_logical_frames_v1_read(s,f,0,&v,sizeof v));
    CHECK(v == UINT64_MAX);
    CHECK(!ores_logical_frames_v1_write(s,f,0,&v,sizeof v));
    CHECK(!ores_logical_frames_v1_pop(s,f));
}
int main(void) {
#ifdef DENY_ALLOC
    /* A separate invocation supplies the deliberate allocator control. */
    if (getenv("ATTO_DENY_CONTROL")) {
        armed=1; void *p=malloc(32); free(p); return 98;
    }
#endif
    OresNativeActorLogicalFramesV1 *s=ores_logical_frames_v1_open(7,1,2,2,16);
    CHECK(s);
#ifdef DENY_ALLOC
    armed=1;
#endif
    OresLogicalFrameV1 stale={0};
    for (unsigned i=0;i<128;i++) {
        OresLogicalTurnV1 a={0},b={0},extra={0};
        OresLogicalFrameV1 a0={0},a1={0},b0={0},b1={0},reused={0};
        uint64_t x=UINT64_C(1000)+i,y=UINT64_C(2000)+i;
        CHECK(ores_logical_frames_v1_begin(s,7,1,&a));
        CHECK(ores_logical_frames_v1_push(s,a,&a0));
        CHECK(ores_logical_frames_v1_push(s,a,&a1));
        expect_value(s,a0,0); expect_value(s,a1,0);
        if(i) expect_denied(s,stale);
        CHECK(ores_logical_frames_v1_write(s,a0,0,&x,sizeof x));
        CHECK(ores_logical_frames_v1_write(s,a1,0,&y,sizeof y));
        CHECK(ores_logical_frames_v1_park(s,a));
        expect_denied(s,a0); expect_denied(s,a1);
        CHECK(!ores_logical_frames_v1_end(s,a));
        CHECK(!ores_logical_frames_v1_cancel(s,a));
        CHECK(ores_logical_frames_v1_begin(s,7,1,&b));
        CHECK(b.slot!=a.slot);
        CHECK(ores_logical_frames_v1_push(s,b,&b0));
        CHECK(ores_logical_frames_v1_push(s,b,&b1));
        expect_value(s,b0,0); expect_value(s,b1,0);
        CHECK(!ores_logical_frames_v1_claim_parked(s,a));
        CHECK(ores_logical_frames_v1_write(s,b0,0,&y,sizeof y));
        CHECK(ores_logical_frames_v1_write(s,b1,0,&x,sizeof x));
        CHECK(ores_logical_frames_v1_park(s,b));
        CHECK(!ores_logical_frames_v1_begin(s,7,1,&extra));
        CHECK(!ores_logical_frames_v1_close(s));
        for(unsigned j=0;j<4;j++) {
            CHECK(ores_logical_frames_v1_claim_parked(s,a));
            expect_value(s,a0,x); expect_value(s,a1,y);
            expect_denied(s,b0); expect_denied(s,b1);
            CHECK(!ores_logical_frames_v1_pop(s,a0));
            CHECK(!ores_logical_frames_v1_claim_parked(s,b));
            CHECK(ores_logical_frames_v1_park(s,a));
            CHECK(ores_logical_frames_v1_claim_parked(s,b));
            expect_value(s,b0,y); expect_value(s,b1,x);
            expect_denied(s,a0); expect_denied(s,a1);
            CHECK(ores_logical_frames_v1_park(s,b));
        }
        CHECK(ores_logical_frames_v1_claim_parked(s,a));
        CHECK(ores_logical_frames_v1_pop(s,a1));
        CHECK(ores_logical_frames_v1_push(s,a,&reused));
        expect_value(s,reused,0); expect_denied(s,a1);
        CHECK(ores_logical_frames_v1_pop(s,reused));
        CHECK(ores_logical_frames_v1_pop(s,a0));
        CHECK(ores_logical_frames_v1_end(s,a));
        CHECK(!ores_logical_frames_v1_claim_parked(s,a));
        CHECK(ores_logical_frames_v1_claim_parked(s,b));
        expect_value(s,b0,y); expect_value(s,b1,x);
        CHECK(ores_logical_frames_v1_cancel(s,b));
        stale=b1;
    }
#ifdef DENY_ALLOC
    armed=0;
#endif
    CHECK(ores_logical_frames_v1_close(s));
    puts("PARKED_FRAME_RETENTION_PASS histories=128 alternating_claims=1024");
}
