#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fail:%d %s\n", __LINE__, #c); abort(); } } while (0)

static _Atomic int simultaneous = 0;
typedef struct {
    OresNativeActorLogicalFramesV1* stack;
    int success;
} Worker;
static void* concurrent(void* ptr) {
    Worker* w = ptr;
    OresLogicalTurnV1 t = {0}; OresLogicalFrameV1 f = {0};
    uint32_t x = 42, y = 0;
    if (!ores_logical_frames_v1_begin(w->stack, 7, 1, &t)) return NULL;
    atomic_fetch_add_explicit(&simultaneous, 1, memory_order_release);
    while (atomic_load_explicit(&simultaneous, memory_order_acquire) != 2) sched_yield();
    w->success = ores_logical_frames_v1_push(w->stack, t, &f) &&
        ores_logical_frames_v1_write(w->stack, f, 0, &x, sizeof x) &&
        ores_logical_frames_v1_read(w->stack, f, 0, &y, sizeof y) && y == 42 &&
        ores_logical_frames_v1_pop(w->stack, f) &&
        ores_logical_frames_v1_end(w->stack, t);
    return NULL;
}

typedef struct {
    OresNativeActorLogicalFramesV1* stack;
    OresLogicalFrameV1 frame;
    atomic_int stage;
} Handoff;

static void* claim_after_handoff(void* opaque) {
    Handoff* handoff = opaque;
    uint32_t value = 0;
    CHECK(!ores_logical_frames_v1_claim_parked(handoff->stack, handoff->frame.turn));
    CHECK(!ores_logical_frames_v1_read(handoff->stack, handoff->frame, 0, &value, sizeof value));
    atomic_store(&handoff->stage, 1);
    while (atomic_load(&handoff->stage) == 1) sched_yield();
    CHECK(ores_logical_frames_v1_claim_parked(handoff->stack, handoff->frame.turn));
    CHECK(!ores_logical_frames_v1_claim_parked(handoff->stack, handoff->frame.turn));
    CHECK(ores_logical_frames_v1_read(handoff->stack, handoff->frame, 0, &value, sizeof value));
    CHECK(value == 42);
    CHECK(ores_logical_frames_v1_pop(handoff->stack, handoff->frame));
    CHECK(ores_logical_frames_v1_end(handoff->stack, handoff->frame.turn));
    return NULL;
}

static void test_physical_handoff(void) {
    OresNativeActorLogicalFramesV1* s = ores_logical_frames_v1_open(7, 1, 1, 1, 16);
    Handoff handoff = {.stack = s};
    OresLogicalTurnV1 turn, next;
    uint32_t value = 42;
    CHECK(ores_logical_frames_v1_begin(s, 7, 1, &turn));
    CHECK(ores_logical_frames_v1_push(s, turn, &handoff.frame));
    CHECK(ores_logical_frames_v1_write(s, handoff.frame, 0, &value, sizeof value));
    pthread_t other;
    CHECK(pthread_create(&other, NULL, claim_after_handoff, &handoff) == 0);
    while (!atomic_load(&handoff.stage)) sched_yield();
    CHECK(ores_logical_frames_v1_park(s, turn));
    CHECK(!ores_logical_frames_v1_read(s, handoff.frame, 0, &value, sizeof value));
    CHECK(!ores_logical_frames_v1_begin(s, 7, 1, &next));
    CHECK(!ores_logical_frames_v1_close(s));
    atomic_store(&handoff.stage, 2);
    CHECK(pthread_join(other, NULL) == 0);
    CHECK(!ores_logical_frames_v1_claim_parked(s, turn));
    CHECK(ores_logical_frames_v1_close(s));
}

static void bounded_frame_refinement(void) {
    unsigned transitions=0;
    for (unsigned trace=0; trace<32768; ++trace) {
        OresNativeActorLogicalFramesV1* s=ores_logical_frames_v1_open(7,1,1,2,16);
        CHECK(s);
        OresLogicalTurnV1 turn={0};
        OresLogicalFrameV1 tokens[5]={0};
        unsigned stack[2]={0}, depth=0, count=0, code=trace;
        uint32_t values[5]={0};
        int active=0;
        for (unsigned step=0;step<5;++step) {
            unsigned action=code%8; code/=8;
            if (action==0) {
                OresLogicalTurnV1 next={0};
                CHECK(ores_logical_frames_v1_begin(s,7,1,&next)==!active);
                if (!active) {turn=next; active=1;}
            } else if (action==1) {
                OresLogicalFrameV1 next={0};
                int ok=active && depth<2;
                CHECK(ores_logical_frames_v1_push(s,turn,&next)==ok);
                if (ok) {
                    tokens[count]=next; stack[depth++]=count;
                    uint32_t out=999;
                    CHECK(ores_logical_frames_v1_read(s,next,0,&out,sizeof out) && out==0);
                    values[count]=step+11;
                    CHECK(ores_logical_frames_v1_write(s,next,0,&values[count],sizeof out));
                    ++count;
                }
            } else if (action==2 || action==3) {
                if (count) {
                    unsigned i=action==2?count-1:0;
                    int ok=active && depth && stack[depth-1]==i;
                    CHECK(ores_logical_frames_v1_pop(s,tokens[i])==ok);
                    if (ok) --depth;
                }
            } else if (action==4) {
                int ok=active && !depth;
                CHECK(ores_logical_frames_v1_end(s,turn)==ok);
                if (ok) active=0;
            } else if (action==5) {
                CHECK(ores_logical_frames_v1_cancel(s,turn)==active);
                active=0; depth=0;
            } else if (action==6) {
                OresLogicalTurnV1 wrong=turn; ++wrong.domain;
                OresLogicalFrameV1 out={0};
                CHECK(!ores_logical_frames_v1_push(s,wrong,&out));
            } else {
                OresLogicalTurnV1 out={0};
                CHECK(!ores_logical_frames_v1_begin(s,8,1,&out));
            }
            for (unsigned i=0;i<count;++i) {
                int live=0;
                for (unsigned j=0;j<depth;++j) if(stack[j]==i) live=1;
                uint32_t out=999;
                CHECK(ores_logical_frames_v1_read(s,tokens[i],0,&out,sizeof out)==live);
                CHECK(out==(live?values[i]:999));
            }
            ++transitions;
        }
        if(active) CHECK(ores_logical_frames_v1_cancel(s,turn));
        CHECK(ores_logical_frames_v1_close(s));
    }
    CHECK(transitions==163840);
    printf("LOGICAL_FRAME_REFINEMENT traces=32768 transitions=%u\n",transitions);
}

int main(void) {
    bounded_frame_refinement();
    test_physical_handoff();
    CHECK(!ores_logical_frames_v1_open(0, 1, 2, 2, 16));
    CHECK(!ores_logical_frames_v1_open(1, 1, 65, 2, 16));
    OresNativeActorLogicalFramesV1* a = ores_logical_frames_v1_open(7, 1, 2, 2, 16);
    OresNativeActorLogicalFramesV1* b = ores_logical_frames_v1_open(8, 1, 1, 1, 16);
    OresNativeActorLogicalFramesV1* duplicate = ores_logical_frames_v1_open(7, 1, 1, 1, 16);
    CHECK(a && b && duplicate);
    OresLogicalTurnV1 ta = {0}, tb = {0};
    OresLogicalFrameV1 f0 = {0}, f1 = {0}, fb = {0};
    CHECK(!ores_logical_frames_v1_begin(a, 8, 1, &ta));
    CHECK(ores_logical_frames_v1_begin(a, 7, 1, &ta));
    CHECK(!ores_logical_frames_v1_begin(a, 7, 1, &tb)); /* same carrier */
    CHECK(!ores_logical_frames_v1_push(duplicate, ta, &f0)); /* domain fence */
    CHECK(ores_logical_frames_v1_push(a, ta, &f0));
    CHECK(ores_logical_frames_v1_push(a, ta, &f1));
    CHECK(!ores_logical_frames_v1_push(a, ta, &fb)); /* quota actor-local */
    CHECK(!ores_logical_frames_v1_end(a, ta)); /* cannot leak frames */
    uint32_t data = 0xfeedbeef, out = 0;
    CHECK(ores_logical_frames_v1_write(a, f0, 0, &data, sizeof data));
    CHECK(ores_logical_frames_v1_read(a, f0, 0, &out, sizeof out) && out == data);
    CHECK(!ores_logical_frames_v1_read(a, f0, 15, &out, sizeof out));
    CHECK(!ores_logical_frames_v1_pop(a, f0)); /* LIFO */
    CHECK(ores_logical_frames_v1_cancel(a, ta));
    CHECK(!ores_logical_frames_v1_read(a, f0, 0, &out, sizeof out));
    CHECK(!ores_logical_frames_v1_pop(a, f1));
    CHECK(ores_logical_frames_v1_begin(a, 7, 1, &ta));
    CHECK(ores_logical_frames_v1_push(a, ta, &f1));
    CHECK(!ores_logical_frames_v1_read(a, f0, 0, &out, sizeof out));
    CHECK(ores_logical_frames_v1_read(a, f1, 0, &out, sizeof out) && out == 0);
    CHECK(!ores_logical_frames_v1_close(a)); /* active turn */
    CHECK(ores_logical_frames_v1_pop(a, f1));
    CHECK(ores_logical_frames_v1_end(a, ta));
    CHECK(ores_logical_frames_v1_begin(b, 8, 1, &tb));
    CHECK(ores_logical_frames_v1_push(b, tb, &fb));
    CHECK(ores_logical_frames_v1_pop(b, fb));
    CHECK(ores_logical_frames_v1_end(b, tb));
    /* Two physical carriers can hold independent actor turns concurrently. */
    Worker w1 = {a, 0}, w2 = {a, 0};
    pthread_t p1, p2;
    CHECK(pthread_create(&p1, NULL, concurrent, &w1) == 0);
    CHECK(pthread_create(&p2, NULL, concurrent, &w2) == 0);
    CHECK(pthread_join(p1, NULL) == 0);
    CHECK(pthread_join(p2, NULL) == 0);
    CHECK(w1.success && w2.success);
    CHECK(ores_logical_frames_v1_close(a));
    CHECK(ores_logical_frames_v1_close(b));
    CHECK(ores_logical_frames_v1_close(duplicate));
    puts("logical frames: actor quota, LIFO, zeroization, stale handles, concurrent lanes PASS");
    return 0;
}
