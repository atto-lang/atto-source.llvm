/* Caller-owned storage qualification. Only linked allocator references measured. */
#include "oreslang/runtime/NativeTimerWheel.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"storage test line %d: %s\n",__LINE__,#x); abort(); } } while (0)
static unsigned allocs, frees;
void *__real_calloc(size_t n, size_t s);
void __real_free(void *p);
void *__wrap_calloc(size_t n, size_t s) { ++allocs; return __real_calloc(n,s); }
void __wrap_free(void *p) { ++frees; __real_free(p); }
int main(void) {
    uint64_t deadline[6], payload[6];
    int32_t next[6], prev[6], where[6];
    uint32_t generation[6];
    OresTimerWheelStorage storage={4,deadline+1,payload+1,next+1,prev+1,where+1,generation+1};
    OresTimerWheel w;
    memset(&w,0,sizeof(w));
    OresTimerWheel snapshot;
    memcpy(&snapshot,&w,sizeof(w));
    OresTimerWheelStorage bad=storage;
    bad.generation=NULL;
    CHECK(!ores_timer_wheel_init_with_storage(&w,bad,1,0));
    CHECK(!ores_timer_wheel_init_with_storage(&w,storage,0,0));
    bad=storage; bad.capacity=0;
    CHECK(!ores_timer_wheel_init_with_storage(&w,bad,1,0));
    bad.capacity=UINT32_MAX;
    CHECK(!ores_timer_wheel_init_with_storage(&w,bad,1,0));
    CHECK(!memcmp(&snapshot,&w,sizeof(w)));
    deadline[0]=deadline[5]=payload[0]=payload[5]=123;
    next[0]=next[5]=prev[0]=prev[5]=where[0]=where[5]=123;
    generation[0]=generation[5]=123;
    const unsigned a=allocs,f=frees;
    for (unsigned i=0;i<10000;++i) {
        CHECK(ores_timer_wheel_init_with_storage(&w,storage,7,0));
        CHECK(!w.owns_storage && w.capacity==4);
        uint64_t h[4];
        for (unsigned j=0;j<4;++j) {h[j]=ores_timer_wheel_arm(&w,7+j*7,j); CHECK(h[j]);}
        CHECK(!ores_timer_wheel_arm(&w,35,5));
        CHECK(ores_timer_wheel_cancel(&w,h[1]));
        OresTimerExpired out[4];
        CHECK(ores_timer_wheel_poll(&w,28,out,4)==3);
        CHECK(out[0].handle==h[0] && out[1].handle==h[2] && out[2].handle==h[3]);
        CHECK(w.size==0);
        ores_timer_wheel_destroy(&w);
        ores_timer_wheel_destroy(&w);
        CHECK(!ores_timer_wheel_arm(&w,1,0));
        CHECK(!ores_timer_wheel_cancel(&w,h[0]));
        CHECK(ores_timer_wheel_poll(&w,1,out,4)==0);
        CHECK(ores_timer_wheel_next_deadline_ns(&w)==ORES_TIMER_NO_DEADLINE);
        CHECK(allocs==a && frees==f);
        CHECK(deadline[0]==123 && deadline[5]==123 && payload[0]==123 && payload[5]==123);
        CHECK(next[0]==123 && next[5]==123 && prev[0]==123 && prev[5]==123);
        CHECK(where[0]==123 && where[5]==123 && generation[0]==123 && generation[5]==123);
    }
    CHECK(ores_timer_wheel_init(&w,4,7,0) && w.owns_storage);
    CHECK(allocs==a+6 && frees==f);
    ores_timer_wheel_destroy(&w); ores_timer_wheel_destroy(&w);
    CHECK(allocs==a+6 && frees==f+6);
    puts("TIMER_STORAGE_PASS borrowed_cycles=10000 invalid_descriptors=4 borrowed_calloc_free=0 owned_allocations=6 owned_frees=6");
}
