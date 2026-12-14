#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/SourceActorBootstrap.h"
#include "oreslang/runtime/NativeOresVM.h"
#include <dlfcn.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"task route line %d: %s\n",__LINE__,#x); abort(); } } while (0)

typedef struct {
    AttoActorCodeLeaseV1 base;
    atomic_int released;
} Pin;
typedef struct {
    void* dl;
    OresSourceActorInit init;
    AttoActorTaskRouteV1 route;
} Image;
static atomic_int hold_timer, entered, proceed;
static void release(AttoActorCodeLeaseV1* raw) {
    Pin* p=(Pin*)raw;
    CHECK(atomic_exchange(&p->released,1)==0);
}
static void pin_init(Pin* p) {
    p->base.release=release;
    atomic_init(&p->released,0);
}
static void resolve(void* dl,const char* name,void* out,size_t size) {
    (void)dlerror(); void* raw=dlsym(dl,name);
    CHECK(!dlerror() && raw && size==sizeof raw);
    memcpy(out,&raw,size);
}
static Image load(const char* path) {
    Image i={0};
    i.dl=dlopen(path,RTLD_NOW|RTLD_LOCAL); CHECK(i.dl);
    resolve(i.dl,"oreslang_actor_Worker_init",&i.init,sizeof i.init);
    resolve(i.dl,"oreslang_actor_Worker_task_body",&i.route.body,sizeof i.route.body);
    resolve(i.dl,"oreslang_actor_Worker_task_resume",&i.route.resume,sizeof i.route.resume);
    (void)dlerror();
    i.route.steps=dlsym(i.dl,"oreslang_actor_Worker_task_steps");
    CHECK(!dlerror() && i.route.steps);
    i.route.step_count=1;
    CHECK(i.route.steps[0].kind==ORES_SOURCE_ACTOR_TASK_SLEEP &&
        i.route.steps[0].delay_ns==1000000);
    return i;
}
static void pause_ms(void) {
    struct timespec t={0,1000000}; (void)nanosleep(&t,NULL);
}
static void wait_flag(atomic_int* flag) {
    for (unsigned n=0;n<10000 && !atomic_load(flag);++n) pause_ms();
    CHECK(atomic_load(flag));
}
int __real_ores_native_vm_actor_arm_wake_timer(OresNativeVM*,enum OresNativeVMDomain,
    OresNativeWakeTicket,uint64_t);
int __wrap_ores_native_vm_actor_arm_wake_timer(OresNativeVM* vm,enum OresNativeVMDomain domain,
    OresNativeWakeTicket ticket,uint64_t ns) {
    if(atomic_exchange(&hold_timer,0)) {
        CHECK(ticket.code_generation==1);
        atomic_store(&entered,1);
        while(!atomic_load(&proceed)) sched_yield();
    }
    return __real_ores_native_vm_actor_arm_wake_timer(vm,domain,ticket,ns);
}
static OresSourceActorMessageReceipt receipt(OresSourceActorId id) {
    OresSourceActorMessageReceipt r;
    CHECK(oreslang_source_actor_message_receipt_id(id,&r));
    return r;
}
static void expect(OresSourceActorId id,uint64_t count,int64_t result) {
    for(unsigned n=0;n<10000 && receipt(id).processed_callbacks<count;++n) pause_ms();
    OresSourceActorMessageReceipt r=receipt(id);
    CHECK(r.processed_callbacks==count && r.successful_messages==count);
    CHECK(!r.failed_messages && r.last_success_result==result);
}
static void generation(OresSourceActorId id,uint64_t p,uint64_t a) {
    uint64_t published=0,adopted=0;
    CHECK(atto_source_actor_code_generation_v1(id,&published,&adopted));
    CHECK(published==p && adopted==a);
}
int main(int argc,char** argv) {
    CHECK(argc==3);
    Image a=load(argv[1]),b=load(argv[2]);
    /* All task entries and the immutable timer plan come from compiled Atto. */
    Pin pa,pb,peer,pending; pin_init(&pa); pin_init(&pb); pin_init(&peer); pin_init(&pending);
    atomic_init(&hold_timer,1); atomic_init(&entered,0); atomic_init(&proceed,0);
    OresSourceActorId id=atto_source_actor_spawn_task_leased_v1(a.init,1,a.route,&pa.base);
    CHECK(oreslang_source_actor_wait_ready_blocking_id(id)==ORES_SOURCE_ACTOR_STARTUP_READY);
    CHECK(oreslang_source_actor_try_send_id(id,1));
    wait_flag(&entered); /* old logical frame parked, TASK is arming timer */
    CHECK(receipt(id).processed_callbacks==0 && !atomic_load(&pa.released));
    uint64_t gen=99;
    CHECK(atto_source_actor_publish_task_code_v1(id,2,b.route,&pb.base,1,&gen)==ATTO_ACTOR_CODE_SHAPE_MISMATCH && gen==99);
    CHECK(atto_source_actor_publish_task_code_v1(id,1,b.route,&pb.base,0,&gen)==ATTO_ACTOR_CODE_STALE_GENERATION && gen==99);
    AttoActorTaskRouteV1 invalid=b.route; invalid.steps=NULL;
    CHECK(atto_source_actor_publish_task_code_v1(id,1,invalid,&pb.base,1,&gen)==ATTO_ACTOR_CODE_SHAPE_MISMATCH && gen==99);
    CHECK(atto_source_actor_publish_task_code_v1(id,1,b.route,&pb.base,1,&gen)==ATTO_ACTOR_CODE_OK && gen==2);
    generation(id,2,1);
    CHECK(atto_source_actor_publish_task_code_v1(id,1,b.route,&pb.base,2,&gen)==ATTO_ACTOR_CODE_SHAPE_MISMATCH && gen==2);
    CHECK(atto_source_actor_publish_task_code_v1(id,1,a.route,&pa.base,2,&gen)==ATTO_ACTOR_CODE_SHAPE_MISMATCH && gen==2);
    CHECK(!atomic_load(&pa.released) && !atomic_load(&pb.released));
    /* Separate actor on new image runs while the first actor is parked. */
    OresSourceActorId other=atto_source_actor_spawn_task_leased_v1(b.init,1,b.route,&peer.base);
    CHECK(oreslang_source_actor_wait_ready_blocking_id(other)==ORES_SOURCE_ACTOR_STARTUP_READY);
    CHECK(oreslang_source_actor_try_send_id(other,1)); expect(other,1,84);
    CHECK(!atomic_load(&pa.released) && receipt(id).processed_callbacks==0);
    atomic_store(&proceed,1);
    expect(id,1,42); generation(id,2,1);
    CHECK(!atomic_load(&pa.released));
    CHECK(oreslang_source_actor_try_send_id(id,1)); expect(id,2,84);
    generation(id,2,2); wait_flag(&pa.released);
    CHECK(dlclose(a.dl)==0);
    /* Pending route never adopted: STOP must drop both distinct pins. */
    CHECK(atto_source_actor_publish_task_code_v1(id,1,b.route,&pending.base,2,&gen)==ATTO_ACTOR_CODE_OK && gen==3);
    generation(id,3,2);
    oreslang_source_actor_stop_id(id);
    CHECK(atomic_load(&pb.released) && atomic_load(&pending.released));
    CHECK(!atomic_load(&peer.released));
    oreslang_source_actor_stop_id(other);
    CHECK(atomic_load(&peer.released));
    /* STOP while retained DATA is still parked. No old callback/plan can
     * be reclaimed until the actual physical cleanup and join return. */
    Pin stop_current, stop_pending; pin_init(&stop_current); pin_init(&stop_pending);
    AttoActorTaskRouteV1 parked=b.route;
    atomic_store(&hold_timer,1); atomic_store(&entered,0); atomic_store(&proceed,0);
    OresSourceActorId stopped=atto_source_actor_spawn_task_leased_v1(b.init,1,parked,&stop_current.base);
    CHECK(oreslang_source_actor_wait_ready_blocking_id(stopped)==ORES_SOURCE_ACTOR_STARTUP_READY);
    CHECK(oreslang_source_actor_try_send_id(stopped,1)); wait_flag(&entered);
    CHECK(atto_source_actor_publish_task_code_v1(stopped,1,b.route,&stop_pending.base,1,&gen)==ATTO_ACTOR_CODE_OK);
    CHECK(oreslang_source_actor_try_request_stop_id(stopped));
    CHECK(!atomic_load(&stop_current.released) && !atomic_load(&stop_pending.released));
    atomic_store(&proceed,1);
    oreslang_source_actor_join_done_id(stopped);
    CHECK(atomic_load(&stop_current.released) && atomic_load(&stop_pending.released));
    CHECK(!oreslang_source_actor_try_send_id(stopped,1));
    CHECK(dlclose(b.dl)==0);
    puts("ATTO_TASK_ROUTE_GUEST_PASS old=42 new=84 peer=84 releases=6 stop_parked=1");
    return 0;
}
