/* Linux GNU/Clang linker-wrap witness for the actual scalar actor heap.
 * Count direct libc allocator references from the linked objects, not every
 * allocation inside shared libraries, OS, or arbitrary guest code. */
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include <assert.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static uint64_t mallocs, callocs, reallocs, frees;
/* Track the two real backing allocations only in the retirement test.
 * The wrapper inspects live storage immediately before the real free,
 * never a dangling pointer. No allocator is called to record a receipt. */
static int track_retirement;
static struct { void *ptr; size_t bytes; } tracked[2];
static unsigned tracked_count, scrubbed_count;
void *__real_malloc(size_t);
void *__real_calloc(size_t,size_t);
void *__real_realloc(void *,size_t);
void __real_free(void *);
void *__wrap_malloc(size_t n){++mallocs;return __real_malloc(n);}
void *__wrap_calloc(size_t n,size_t s){
  ++callocs;
  void *p=__real_calloc(n,s);
  if(track_retirement && p){
    assert(s==0 || n<=SIZE_MAX/s);
    assert(tracked_count<2);
    tracked[tracked_count].ptr=p;
    tracked[tracked_count++].bytes=n*s;
  }
  return p;
}
void *__wrap_realloc(void *p,size_t n){++reallocs;return __real_realloc(p,n);}
void __wrap_free(void *p){
  ++frees;
  if(track_retirement){
    unsigned i=0;
    while(i<tracked_count && tracked[i].ptr!=p)++i;
    assert(i<tracked_count && p);
    const volatile unsigned char *bytes=p;
    for(size_t j=0;j<tracked[i].bytes;j++)assert(bytes[j]==0);
    tracked[i].ptr=NULL;
    ++scrubbed_count;
  }
  __real_free(p);
}

static void exercise(int trace){
  const uint64_t turns=16384;
  /* Validate instrumentation before taking the allocation baseline. */
  void *(*volatile m)(size_t)=malloc;
  void *(*volatile c)(size_t,size_t)=calloc;
  void *(*volatile r)(void*,size_t)=realloc;
  void (*volatile f)(void*)=free;
  void *p=m(8); assert(p); p=r(p,16);assert(p);f(p);
  p=c(1,8);assert(p);f(p);
  assert(mallocs==1&&callocs==1&&reallocs==1&&frees==2);
  const uint64_t m0=mallocs,c0=callocs,r0=reallocs,f0=frees;
  OresActorI64Heap *heap=ores_actor_i64_heap_open(7,1,128);
  assert(callocs==c0+1&&mallocs==m0&&reallocs==r0&&frees==f0);
  if(trace) assert(ores_actor_i64_heap_trace_enable(heap,16));
  assert(callocs==c0+1+(uint64_t)trace);
  const uint64_t expected_allocs=c0+1+(uint64_t)trace;
  OresActorTurn t=ores_actor_i64_heap_enter(heap,7,1);
  ores_actor_i64_heap_field_init_mutable(heap,t.domain,t.epoch,0,42);
  OresActorSlot keep=ores_actor_i64_heap_new(heap,t,17);
  ores_actor_i64_heap_leave(heap,t);
  for(uint64_t i=0;i<turns;i++){
    t=ores_actor_i64_heap_enter(heap,7,1);
    OresActorSlot slot=ores_actor_i64_heap_new(heap,t,(int64_t)i);
    assert(ores_actor_i64_heap_read(heap,t,slot)==(int64_t)i);
    ores_actor_i64_heap_write(heap,t,slot,42);
    OresActorLoan loans[64];
    for(unsigned j=0;j<64;j++)loans[j]=ores_actor_i64_heap_borrow(heap,t,slot);
    assert(ores_actor_i64_heap_read(heap,t,slot)==42);
    ores_actor_i64_heap_leave(heap,t);
    t=ores_actor_i64_heap_enter(heap,7,1);
    for(unsigned j=0;j<64;j++){
      assert(ores_actor_i64_heap_read(heap,t,slot)==42);
      ores_actor_i64_heap_release(heap,loans[j]);
    }
    ores_actor_i64_heap_write(heap,t,slot,43);
    assert(ores_actor_i64_heap_read(heap,t,slot)==43);
    ores_actor_i64_heap_drop(heap,t,slot);
    assert(ores_actor_i64_heap_read(heap,t,keep)==17);
    ores_actor_i64_heap_field_write(heap,t.domain,t.epoch,0,(int64_t)i);
    assert(ores_actor_i64_heap_field_read(heap,t.domain,t.epoch,0)==(int64_t)i);
    ores_actor_i64_heap_leave(heap,t);
  }
  if(trace){
    OresActorHeapAccessEvent records[16];
    OresActorHeapAccessSummary summary={0};
    assert(!ores_actor_i64_heap_trace_snapshot(heap,records,16,&summary));
    assert(summary.enabled && summary.stored==16 && summary.dropped>0);
  }
  /* Retiring an actor with a suspended loan must not release its heap. */
  t=ores_actor_i64_heap_enter(heap,7,1);
  OresActorLoan outstanding=ores_actor_i64_heap_borrow(heap,t,keep);
  ores_actor_i64_heap_leave(heap,t);
  ores_actor_i64_heap_retire(heap);
  assert(!ores_actor_i64_heap_try_destroy(heap));
  assert(frees==f0);
  ores_actor_i64_heap_release(heap,outstanding);
  assert(mallocs==m0&&callocs==expected_allocs&&reallocs==r0&&frees==f0);
  assert(ores_actor_i64_heap_try_destroy(heap));
  assert(mallocs==m0&&callocs==expected_allocs&&reallocs==r0&&frees==f0+1+(uint64_t)trace);
  printf("LLVM_ACTOR_HEAP_ZERO_ALLOC trace=%d turns=%" PRIu64 " shared_loans=%" PRIu64 " setup_calloc=%d hot_alloc=0 hot_free=0 destroy_free=%d\n",trace,turns*2+2,turns*64+1,1+trace,1+trace);
}
/* All 24 release permutations, split across two referents. Retire once
 * while both the carrier and loans survive, then after leaving the turn
 * try destruction after each proper prefix of the release order.
 * The external owner fences every callback before final destruction.
 * This is a serialized real-heap refinement, not a concurrent proof. */
static void retirement_permutations(int trace){
  unsigned permutations=0,denied=0;
  for(unsigned a=0;a<4;a++)for(unsigned b=0;b<4;b++)
  for(unsigned c=0;c<4;c++)for(unsigned d=0;d<4;d++){
    if(a==b||a==c||a==d||b==c||b==d||c==d)continue;
    unsigned order[4]={a,b,c,d};
    const uint64_t m0=mallocs,c0=callocs,r0=reallocs,f0=frees;
    tracked_count=scrubbed_count=0;
    track_retirement=1;
    OresActorI64Heap *heap=ores_actor_i64_heap_open(9,permutations+1,4);
    assert(heap);
    if(trace)assert(ores_actor_i64_heap_trace_enable(heap,16));
    assert(tracked_count==1u+(unsigned)trace);
    OresActorTurn t=ores_actor_i64_heap_enter(heap,9,permutations+1);
    OresActorSlot slots[2]={
      ores_actor_i64_heap_new(heap,t,INT64_C(0x123456789abc)),
      ores_actor_i64_heap_new(heap,t,INT64_C(0x23456789abcd))
    };
    OresActorLoan loan[4];
    for(unsigned j=0;j<4;j++){
      loan[j]=ores_actor_i64_heap_borrow(heap,t,slots[j%2]);
      assert(loan[j].nonce!=0);
      for(unsigned k=0;k<j;k++)assert(loan[k].nonce!=loan[j].nonce);
    }
    ores_actor_i64_heap_retire(heap);
    assert(!ores_actor_i64_heap_try_destroy(heap));++denied;
    ores_actor_i64_heap_leave(heap,t);
    assert(!ores_actor_i64_heap_try_destroy(heap));++denied;
    for(unsigned j=0;j<4;j++){
      ores_actor_i64_heap_release(heap,loan[order[j]]);
      if(j<3){assert(!ores_actor_i64_heap_try_destroy(heap));++denied;}
      assert(frees==f0 && scrubbed_count==0);
      assert(mallocs==m0 && callocs==c0+1u+(unsigned)trace && reallocs==r0);
    }
    assert(ores_actor_i64_heap_try_destroy(heap));
    assert(frees==f0+1u+(unsigned)trace);
    assert(scrubbed_count==tracked_count);
    for(unsigned j=0;j<tracked_count;j++)assert(tracked[j].ptr==NULL);
    track_retirement=0;
    ++permutations;
  }
  assert(permutations==24 && denied==120);
  printf("LLVM_MULTI_LOAN_RETIREMENT trace=%d permutations=%u denied=%u physical_scrubs=%u\\n",
         trace,permutations,denied,permutations*(1u+(unsigned)trace));
}
int main(void){
  exercise(0);mallocs=callocs=reallocs=frees=0;exercise(1);
  retirement_permutations(0);retirement_permutations(1);
  return 0;
}
