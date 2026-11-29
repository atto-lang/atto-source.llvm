/* Real compiler-emitted Counter initializer and handler. Host-driven
 * lifecycle; NOT canonical sealed-state source or scheduler/async parity. */
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
extern void oreslang_actor_Counter_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int64_t oreslang_actor_Counter_on_message(OresActorI64Heap*, uint64_t, uint64_t, int64_t);
extern void* __real_calloc(size_t, size_t);
extern void __real_free(void*);
static void* live;
static size_t live_bytes, opens, frees, turns;
static int in_turn;
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"churn assertion line %d: %s\n",__LINE__,#x); abort(); } } while (0)
void* __wrap_calloc(size_t n, size_t size) {
    CHECK(!in_turn && !live && n && size && n <= SIZE_MAX / size);
    live = __real_calloc(n,size);
    CHECK(live);
    live_bytes = n*size;
    ++opens;
    return live;
}
void* __wrap_malloc(size_t n) { (void)n; CHECK(0); return NULL; }
void* __wrap_realloc(void* p,size_t n) { (void)p; (void)n; CHECK(0); return NULL; }
void __wrap_free(void* p) {
    if (!p) return;
    CHECK(!in_turn && p == live);
    const volatile unsigned char* bytes = p;
    for (size_t i=0;i<live_bytes;++i) CHECK(bytes[i]==0);
    ++frees;
    live=NULL;
    live_bytes=0;
    __real_free(p);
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
        for (int64_t i=1;i<=2;++i) {
            in_turn=1;
            t=ores_actor_i64_heap_enter(h,1001,gen);
            CHECK(t.domain==last_domain);
            CHECK(oreslang_actor_Counter_on_message(h,t.domain,t.epoch,1)==i);
            ++turns;
            ores_actor_i64_heap_leave(h,t);
            in_turn=0;
        }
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
    CHECK(opens==128 && frees==128 && turns==256);
    puts("AOT_COUNTER_CHURN_PASS incarnations=128 handler_turns=256 allocations=128 frees=128 turn_allocations=0 loan_deferred=128 physical_scrub=128");
    return 0;
}
