// Host scheduler integration: two physical carriers, single-flight actor turns,
// release/requeue visibility and exact progress. Not a compiled guest or RT test.
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeActorScheduler.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"HANDOFF_FAIL line=%d\n",__LINE__); abort(); } } while(0)
enum { ACTORS=2, TURNS=257, WORK=128 };
typedef struct { atomic_uint active, done; unsigned turns; uint64_t value; pthread_t first; } Lane;
typedef struct { OresNativeActorScheduler *s; OresNativeActorRef actors[ACTORS]; Lane lanes[ACTORS]; atomic_uint entered; } State;
static uint64_t mix(uint64_t x) { return x*UINT64_C(6364136223846793005)+UINT64_C(1442695040888963407); }
static void advance(State *s,size_t slot,uint64_t payload,int initial) {
 CHECK(slot<ACTORS && payload==1);
 Lane *l=&s->lanes[slot];
 CHECK(atomic_exchange_explicit(&l->active,1,memory_order_acq_rel)==0);
 if(initial) {
  CHECK(l->turns==0); l->first=pthread_self();
  atomic_fetch_add_explicit(&s->entered,1,memory_order_release);
  struct timespec start,now; CHECK(clock_gettime(CLOCK_MONOTONIC,&start)==0);
  while(atomic_load_explicit(&s->entered,memory_order_acquire)!=ACTORS) {
   CHECK(clock_gettime(CLOCK_MONOTONIC,&now)==0 && now.tv_sec-start.tv_sec<10); sched_yield();
  }
 } else CHECK(l->turns>0);
 for(unsigned i=0;i<WORK;i++) l->value=mix(l->value);
 ++l->turns; CHECK(l->turns<=TURNS);
 if(l->turns<TURNS) {
  CHECK(ores_native_actor_scheduler_try_schedule_cooperation(s->s,s->actors[slot],1)==ORES_NATIVE_TASK_ACCEPTED);
  CHECK(ores_native_actor_scheduler_try_schedule_cooperation(s->s,s->actors[slot],1)==ORES_NATIVE_TASK_MAILBOX_FULL);
 } else atomic_store_explicit(&l->done,1,memory_order_release);
 CHECK(atomic_exchange_explicit(&l->active,0,memory_order_acq_rel)==1);
}
static void data(void *raw,size_t slot,uint64_t p){advance(raw,slot,p,1);}
static void task(void *raw,size_t slot,uint64_t p){advance(raw,slot,p,0);}
static void cancelled(void *raw,size_t slot,uint64_t p){(void)raw;(void)slot;(void)p;CHECK(0);}
static void run(OresNativeQueuePolicy policy) {
 State s={0}; atomic_init(&s.entered,0);
 for(size_t i=0;i<ACTORS;i++){atomic_init(&s.lanes[i].active,0);atomic_init(&s.lanes[i].done,0);s.lanes[i].value=i+1;}
 OresNativeActorSchedulerOptions opt={.actor_count=ACTORS,.per_actor_capacity=4,.workers=ACTORS,.on_message=data,.on_task=task,.on_task_cancel=cancelled,.ctx=&s};
 s.s=ores_native_actor_scheduler_open_with_options(&opt); CHECK(s.s);
 CHECK(ores_native_actor_scheduler_configure_queue_policy(s.s,policy));
 CHECK(ores_native_actor_scheduler_prestart_carriers(s.s));
 for(size_t i=0;i<ACTORS;i++){s.actors[i]=ores_native_actor_scheduler_spawn(s.s,i);CHECK(s.actors[i].generation);}
 for(size_t i=0;i<ACTORS;i++)CHECK(ores_native_actor_scheduler_try_send(s.s,s.actors[i],1)==ORES_NATIVE_SEND_ACCEPTED);
 struct timespec start,now; CHECK(clock_gettime(CLOCK_MONOTONIC,&start)==0);
 while(!atomic_load_explicit(&s.lanes[0].done,memory_order_acquire)||!atomic_load_explicit(&s.lanes[1].done,memory_order_acquire)){
  CHECK(clock_gettime(CLOCK_MONOTONIC,&now)==0&&now.tv_sec-start.tv_sec<10);sched_yield();
 }
 CHECK(ores_native_actor_scheduler_drain(s.s));
 CHECK(!pthread_equal(s.lanes[0].first,s.lanes[1].first));
 for(size_t i=0;i<ACTORS;i++){
  uint64_t expected=i+1;for(unsigned j=0;j<TURNS*WORK;j++)expected=mix(expected);
  CHECK(s.lanes[i].value==expected&&s.lanes[i].turns==TURNS);
  CHECK(ores_native_actor_scheduler_stop(s.s,s.actors[i]));
 }
 ores_native_actor_scheduler_retire(s.s);CHECK(ores_native_actor_scheduler_drain(s.s));CHECK(ores_native_actor_scheduler_try_destroy(s.s));
}
int main(void){
 for(unsigned i=0;i<8;i++){run(ORES_NATIVE_QUEUE_ROUND_ROBIN);run(ORES_NATIVE_QUEUE_WORK_STEALING);}
 puts("NATIVE_MULTICARRIER_HANDOFF_PASS scenarios=16 actors=32 callbacks=8224 work=1052672");
}
