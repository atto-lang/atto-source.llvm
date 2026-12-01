/* Host-only fault injection and fixed-capacity timer lifecycle checks. */
#include "oreslang/runtime/NativeTimerWheel.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"timer lifecycle line %d: %s\n",__LINE__,#x); abort(); } } while (0)
static unsigned allocations, releases, attempts, fail_at;
void *__real_calloc(size_t n, size_t s);
void __real_free(void *p);
void *__wrap_calloc(size_t n, size_t s) {
    ++attempts;
    if (fail_at && attempts == fail_at) return NULL;
    void *p = __real_calloc(n,s);
    if (p) ++allocations;
    return p;
}
void __wrap_free(void *p) {
    if (p) ++releases;
    __real_free(p);
}
int main(void) {
    for (unsigned i=1;i<=6;++i) {
        OresTimerWheel w;
        attempts=0; fail_at=i;
        const unsigned a=allocations, r=releases;
        CHECK(!ores_timer_wheel_init(&w,4,1,0));
        CHECK(allocations-a==5 && releases-r==5);
        CHECK(w.capacity==0 && w.size==0);
        CHECK(!w.deadline && !w.payload && !w.next && !w.prev && !w.where && !w.generation);
        ores_timer_wheel_destroy(&w);
        CHECK(allocations-a==releases-r);
    }
    fail_at=0;
    OresTimerWheel w;
    CHECK(ores_timer_wheel_init(&w,4,7,0));
    const unsigned a=allocations, r=releases;
    for (uint64_t i=0;i<100000;++i) {
        uint64_t base=i*70;
        uint64_t h[4];
        for (unsigned j=0;j<4;++j) { h[j]=ores_timer_wheel_arm(&w,base+7+j*7,j); CHECK(h[j]); }
        CHECK(!ores_timer_wheel_arm(&w,base+35,9));
        OresTimerExpired out[4];
        CHECK(ores_timer_wheel_poll(&w,base+6,out,4)==0);
        CHECK(ores_timer_wheel_poll(&w,base+28,out,0)==0);
        CHECK(w.size==4);
        CHECK(ores_timer_wheel_cancel(&w,h[1]));
        CHECK(!ores_timer_wheel_cancel(&w,h[1]));
        CHECK(ores_timer_wheel_poll(&w,base+28,out,2)==2);
        CHECK(out[0].handle==h[0] && out[1].handle==h[2]);
        CHECK(ores_timer_wheel_poll(&w,base+28,out,4)==1 && out[0].handle==h[3]);
        for(unsigned j=0;j<4;++j) CHECK(!ores_timer_wheel_is_live(&w,h[j]));
        CHECK(w.size==0 && ores_timer_wheel_next_deadline_ns(&w)==ORES_TIMER_NO_DEADLINE);
        CHECK(allocations==a && releases==r);
    }
    ores_timer_wheel_destroy(&w);
    CHECK(allocations==releases);
    puts("TIMER_LIFECYCLE_PASS fault_cases=6 cycles=100000 live_allocations=0 post_init_calloc_free=0");
}
