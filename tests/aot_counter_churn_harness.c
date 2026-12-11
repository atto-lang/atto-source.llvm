/* Real compiler-emitted Counter initializer and handler. Host-driven
 * lifecycle; NOT canonical sealed-state source or scheduler/async parity. */
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <time.h>
#include "oreslang/runtime/SourceActorBootstrap.h"
extern void oreslang_actor_Counter_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_Counter_on_message(OresActorI64Heap*, uint64_t, uint64_t, int64_t);
extern void* __real_calloc(size_t, size_t);
extern void __real_free(void*);
static void* live;
static size_t live_bytes, opens, frees;
static _Thread_local int in_turn;
static int direct_phase=1;
static atomic_int callbacks;
extern void* __real_malloc(size_t);
extern void* __real_realloc(void*,size_t);
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"churn assertion line %d: %s\n",__LINE__,#x); abort(); } } while (0)
void* __wrap_calloc(size_t n, size_t size) {
    CHECK(!in_turn);
    if (!direct_phase) return __real_calloc(n,size);
    CHECK(!live && n && size && n <= SIZE_MAX / size);
    live = __real_calloc(n,size);
    CHECK(live);
    live_bytes = n*size;
    ++opens;
    return live;
}
void* __wrap_malloc(size_t n) { CHECK(!in_turn && !direct_phase); return __real_malloc(n); }
void* __wrap_realloc(void* p,size_t n) { CHECK(!in_turn && !direct_phase); return __real_realloc(p,n); }
void __wrap_free(void* p) {
    CHECK(!in_turn);
    if (!p) return;
    if (!direct_phase) { __real_free(p); return; }
    CHECK(!in_turn && p == live);
    const volatile unsigned char* bytes = p;
    for (size_t i=0;i<live_bytes;++i) CHECK(bytes[i]==0);
    ++frees;
    live=NULL;
    live_bytes=0;
    __real_free(p);
}
static int64_t checked_receiver(OresActorI64Heap* h,uint64_t d,uint64_t e,int64_t msg) {
    in_turn=1;
    int64_t result=oreslang_actor_Counter_on_message(h,d,e,msg);
    in_turn=0;
    int index=atomic_fetch_add_explicit(&callbacks,1,memory_order_release);
    CHECK(result==index%2+1);
    return result;
}
static void pause_worker(void) {
    struct timespec t={0,1000000};
    nanosleep(&t,NULL);
}
int main(void) {
    uint64_t last_domain=0;
    for (uint64_t gen=1;gen<=128;++gen) {
        OresActorI64Heap* h=ores_actor_i64_heap_open(1001,gen,3);
        CHECK(h && opens==gen && frees==gen-1);
        in_turn=1;
        OresActorTurn t=ores_actor_i64_heap_enter(h,1001,gen);
        CHECK(t.domain && t.domain>last_domain && t.epoch);
        last_domain=t.domain;
        oreslang_actor_Counter_init(h,t.domain,t.epoch);
        ores_actor_i64_heap_leave(h,t);
        in_turn=0;
        in_turn=1;
        t=ores_actor_i64_heap_enter(h,1001,gen);
        OresActorSlot slot=ores_actor_i64_heap_new(h,t,42);
        OresActorLoan loan=ores_actor_i64_heap_borrow(h,t,slot);
        ores_actor_i64_heap_leave(h,t);
        in_turn=0;
        ores_actor_i64_heap_retire(h);
        CHECK(!ores_actor_i64_heap_try_destroy(h));
        CHECK(frees==gen-1 && live==h);
        ores_actor_i64_heap_release(h,loan);
        CHECK(ores_actor_i64_heap_try_destroy(h));
        CHECK(!live && frees==gen);
    }
    CHECK(opens==128 && frees==128);
    puts("AOT_HEAP_LOAN_SCRUB_PASS incarnations=128 allocations=128 frees=128 loan_deferred=128 physical_scrub=128");
    direct_phase=0;
    uint64_t previous=0;
    for (int i=0;i<128;++i) {
        OresSourceActorId id=oreslang_source_actor_spawn_id(oreslang_actor_Counter_init,checked_receiver,1);
        CHECK(id>previous);
        previous=id;
        int attempts=0;
        while (oreslang_source_actor_ready_status_id(id)!=ORES_SOURCE_ACTOR_STARTUP_READY && attempts++<5000) pause_worker();
        CHECK(oreslang_source_actor_ready_status_id(id)==ORES_SOURCE_ACTOR_STARTUP_READY);
        for (int k=0;k<2;++k) {
            CHECK(oreslang_source_actor_try_send_id(id,1));
            int expected=i*2+k+1;
            attempts=0;
            while (atomic_load_explicit(&callbacks,memory_order_acquire)<expected && attempts++<5000) pause_worker();
            CHECK(atomic_load_explicit(&callbacks,memory_order_acquire)==expected);
        }
        oreslang_source_actor_stop_id(id);
        CHECK(!oreslang_source_actor_try_send_id(id,1));
    }
    CHECK(atomic_load(&callbacks)==256);
    puts("AOT_COUNTER_SCHEDULER_CHURN_PASS actors=128 handler_turns=256 intercepted_handler_allocations=0 stale_ids_denied=128");
    return 0;
}
