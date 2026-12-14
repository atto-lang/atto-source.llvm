/* Concrete host scheduler + logical frame integration; not compiler guest parity. */
#include "oreslang/runtime/NativeActorScheduler.h"
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"cooperation slot:%d: %s\n",__LINE__,#x); abort(); } } while (0)
enum { HANDOFF=1000, STEPS=128, TRACE_CAP=512 };
typedef struct { unsigned kind, slot; uint64_t payload; } Event;
typedef struct { Event events[TRACE_CAP]; size_t used; } Trace;
enum { EV_DATA=1, EV_TASK, EV_CANCEL, EV_CLEAN, EV_STOP };
typedef struct {
    OresNativeActorScheduler* s;
    OresNativeActorRef actor, peer;
    OresNativeActorLogicalFramesV1* frames;
    OresLogicalFrameV1 frame;
    OresNativeRetainedDataTicket retained;
    unsigned ordinary, steps, peer_seen, later, cancelled, cleaned, stopped;
    unsigned stop_case;
    Trace trace;
} State;
static void record(State* t,unsigned kind,size_t slot,uint64_t payload) {
    CHECK(t->trace.used<TRACE_CAP && slot<=1);
    t->trace.events[t->trace.used++]=(Event){kind,(unsigned)slot,payload};
}
static int equal_trace(const Trace* a,const Trace* b) {
    if(a->used!=b->used)return 0;
    for(size_t i=0;i<a->used;i++) {
        const Event x=a->events[i],y=b->events[i];
        if(x.kind!=y.kind||x.slot!=y.slot||x.payload!=y.payload)return 0;
    }
    return 1;
}

static void requeue(State* t) {
    CHECK(ores_native_actor_scheduler_try_schedule_cooperation(t->s,t->actor,HANDOFF)==ORES_NATIVE_TASK_ACCEPTED);
    CHECK(ores_native_actor_scheduler_try_schedule_cooperation(t->s,t->actor,HANDOFF)==ORES_NATIVE_TASK_MAILBOX_FULL);
}
static void data(void* raw,size_t slot,uint64_t payload) {
    State* t=raw;
    record(t,EV_DATA,slot,payload);
    if(slot==1) { CHECK(payload==3 && !t->peer_seen); t->peer_seen=1; return; }
    CHECK(slot==0);
    if(payload==2) {
        CHECK(!t->stop_case && t->steps==STEPS && t->peer_seen);
        CHECK(!ores_native_actor_scheduler_retained_data_count(t->s,t->actor));
        ++t->later; return;
    }
    CHECK(payload==1);
    OresLogicalTurnV1 turn={0};
    CHECK(ores_logical_frames_v1_begin(t->frames,1,t->actor.generation,&turn));
    CHECK(ores_logical_frames_v1_push(t->frames,turn,&t->frame));
    uint64_t value=0;
    CHECK(ores_logical_frames_v1_write(t->frames,t->frame,0,&value,sizeof value));
    CHECK(ores_native_actor_scheduler_retain_current_data(t->s,&t->retained));
    CHECK(ores_logical_frames_v1_park(t->frames,turn));
    for(unsigned i=1;i<=ORES_NATIVE_TASK_SLOTS_PER_ACTOR;i++)
        CHECK(ores_native_actor_scheduler_try_schedule_task(t->s,t->actor,i)==ORES_NATIVE_TASK_ACCEPTED);
    CHECK(ores_native_actor_scheduler_try_schedule_task(t->s,t->actor,99)==ORES_NATIVE_TASK_MAILBOX_FULL);
    requeue(t); /* separate cooperation credit must work even with full TASK ring */
}
static void task(void* raw,size_t slot,uint64_t payload) {
    State* t=raw; CHECK(slot==0);
    record(t,EV_TASK,slot,payload);
    CHECK(ores_native_actor_scheduler_is_current_retained_data(t->s,t->retained));
    if(payload!=HANDOFF) {
        CHECK(payload==++t->ordinary && !t->steps);
        return;
    }
    CHECK(t->ordinary==ORES_NATIVE_TASK_SLOTS_PER_ACTOR);
    CHECK(ores_logical_frames_v1_claim_parked(t->frames,t->frame.turn));
    uint64_t value=0;
    CHECK(ores_logical_frames_v1_read(t->frames,t->frame,0,&value,sizeof value));
    CHECK(value==t->steps);
    value=++t->steps;
    if(t->steps<STEPS) {
        CHECK(ores_logical_frames_v1_write(t->frames,t->frame,0,&value,sizeof value));
        CHECK(ores_logical_frames_v1_park(t->frames,t->frame.turn));
        requeue(t);
    } else {
        CHECK(!t->stop_case && t->peer_seen);
        CHECK(ores_logical_frames_v1_pop(t->frames,t->frame));
        CHECK(ores_logical_frames_v1_end(t->frames,t->frame.turn));
        CHECK(ores_native_actor_scheduler_complete_retained_data(t->s,t->retained));
        CHECK(!ores_native_actor_scheduler_complete_retained_data(t->s,t->retained));
    }
}
static void cancelled(void* raw,size_t slot,uint64_t payload) {
    State* t=raw; CHECK(t->stop_case && slot==0 && payload==HANDOFF);
    record(t,EV_CANCEL,slot,payload);
    ++t->cancelled;
}
static int cleanup(void* raw,size_t slot,OresNativeRetainedDataTicket ticket) {
    State* t=raw; CHECK(t->stop_case && slot==0 && !t->cleaned);
    CHECK(ticket.execution_id==t->retained.execution_id && ticket.slot_generation==t->retained.slot_generation);
    CHECK(ores_native_actor_scheduler_is_current_retained_data(t->s,ticket));
    CHECK(ores_logical_frames_v1_claim_parked(t->frames,t->frame.turn));
    CHECK(ores_logical_frames_v1_cancel(t->frames,t->frame.turn));
    record(t,EV_CLEAN,slot,0);
    ++t->cleaned;
    return 1;
}
static void after(void* raw) {
    State* t=raw;
    if(t->stop_case && t->steps==1 && !t->stopped) {
        CHECK(ores_native_actor_scheduler_stop(t->s,t->actor));
        record(t,EV_STOP,0,0);
        t->stopped=1;
    }
    if(t->stop_case ? (t->cleaned && t->cancelled && t->peer_seen) : t->later) {
        if(!t->stopped) CHECK(ores_native_actor_scheduler_stop(t->s,t->actor));
        CHECK(ores_native_actor_scheduler_stop(t->s,t->peer));
        ores_native_actor_scheduler_retire(t->s);
    }
}
static Trace scenario(OresNativeQueuePolicy policy,unsigned stop_case) {
    State t={0}; t.stop_case=stop_case;
    OresNativeActorSchedulerOptions options={.actor_count=2,.per_actor_capacity=4,.workers=1,
        .on_message=data,.ctx=&t,.on_task=task,.on_task_cancel=cancelled};
    t.s=ores_native_actor_scheduler_open_on_caller(&options); CHECK(t.s);
    CHECK(ores_native_actor_scheduler_configure_queue_policy(t.s,policy));
    CHECK(ores_native_actor_scheduler_configure_retained_cleanup(t.s,cleanup));
    t.actor=ores_native_actor_scheduler_spawn(t.s,0); t.peer=ores_native_actor_scheduler_spawn(t.s,1);
    CHECK(t.actor.scheduler_domain && t.peer.scheduler_domain);
    t.frames=ores_logical_frames_v1_open(1,t.actor.generation,1,1,16); CHECK(t.frames);
    CHECK(ores_native_actor_scheduler_try_schedule_cooperation(t.s,t.actor,HANDOFF)==ORES_NATIVE_TASK_FOREIGN_CARRIER);
    CHECK(ores_native_actor_scheduler_try_send(t.s,t.actor,1)==ORES_NATIVE_SEND_ACCEPTED);
    /* STOP case deliberately has no later DATA; test cleanup independently of drain-vs-seal policy. */
    if(!stop_case) CHECK(ores_native_actor_scheduler_try_send(t.s,t.actor,2)==ORES_NATIVE_SEND_ACCEPTED);
    CHECK(ores_native_actor_scheduler_try_send(t.s,t.peer,3)==ORES_NATIVE_SEND_ACCEPTED);
    CHECK(ores_native_actor_scheduler_run_on_caller(t.s,after,&t));
    CHECK(t.ordinary==ORES_NATIVE_TASK_SLOTS_PER_ACTOR && t.peer_seen);
    CHECK(t.steps==(stop_case?1:STEPS));
    CHECK(t.later==(stop_case?0:1) && t.cancelled==stop_case && t.cleaned==stop_case);
    CHECK(!ores_native_actor_scheduler_retained_data_count(t.s,t.actor));
    CHECK(ores_native_actor_scheduler_drain(t.s));
    CHECK(ores_native_actor_scheduler_try_destroy(t.s));
    CHECK(ores_logical_frames_v1_close(t.frames));
    return t.trace;
}
int main(int argc,char** argv) {
    if(argc==3 && !strcmp(argv[1],"--trace") &&
       (!strcmp(argv[2],"0") || !strcmp(argv[2],"1"))) {
        const unsigned stop=(unsigned)(argv[2][0]-'0');
        const Trace trace=scenario(ORES_NATIVE_QUEUE_ROUND_ROBIN,stop);
        // The trailer is emitted only after all scenario cleanup assertions.
        // These are observable callback records, NOT internal scheduler decisions.
        for(size_t i=0;i<trace.used;i++) {
            const Event e=trace.events[i];
            printf("%zu\t%u\t%u\t%" PRIu64 "\n",i,e.kind,e.slot,e.payload);
        }
        printf("END\t%zu\n",trace.used);
        return ferror(stdout) ? 1 : 0;
    }
    if(argc!=1)return 2;
    const OresNativeQueuePolicy policies[]={ORES_NATIVE_QUEUE_AUTO,ORES_NATIVE_QUEUE_ROUND_ROBIN,ORES_NATIVE_QUEUE_WORK_STEALING};
    for(unsigned i=0;i<3;i++){(void)scenario(policies[i],0);(void)scenario(policies[i],1);}
    puts("NATIVE_COOPERATION_SLOT_PASS scenarios=6 normal_handoffs=384 stopped_handoffs=3");
    // Observe actual native scheduler callbacks. Only explicit one-carrier
    // round robin is asserted deterministic; no cross-policy order claim.
    for(unsigned stop=0;stop<2;stop++) {
        Trace expected=scenario(ORES_NATIVE_QUEUE_ROUND_ROBIN,stop);
        CHECK(expected.used>0 && expected.used<TRACE_CAP);
        for(unsigned trial=0;trial<16;trial++){
            Trace actual=scenario(ORES_NATIVE_QUEUE_ROUND_ROBIN,stop);
            CHECK(equal_trace(&expected,&actual));
        }
        Trace altered=expected;
        altered.events[0].payload^=1;
        CHECK(!equal_trace(&expected,&altered));
        altered=expected; --altered.used;
        CHECK(!equal_trace(&expected,&altered));
        CHECK(expected.used>=2);
        altered=expected; Event swap=altered.events[0]; altered.events[0]=altered.events[1]; altered.events[1]=swap;
        CHECK(!equal_trace(&expected,&altered));
        printf("NATIVE_CALLBACK_TRACE_PASS stop=%u events=%zu repeats=16 controls=3\n",stop,expected.used);
    }
}
