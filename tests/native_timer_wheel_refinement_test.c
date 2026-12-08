/* Bounded concrete refinement of fixed-capacity timer storage (host only).
 * Single serialized owner; no OS scheduling or guest execution claim. */
#include "oreslang/runtime/NativeTimerWheel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"timer refinement line %d: %s\n",__LINE__,#x); abort(); } } while (0)
enum { CAP = 2, EVENTS = 9, DEPTH = 6 };
typedef struct {
    OresTimerWheel w;
    uint64_t d[CAP], p[CAP];
    int32_t n[CAP], prev[CAP], where[CAP];
    uint32_t gen[CAP];
    uint64_t handles[DEPTH], deadlines[DEPTH];
    unsigned char live[DEPTH];
    unsigned used;
    uint64_t now;
} State;
static unsigned long long transitions, leaves, boundary_checks;
static void bind(State* s) {
    s->w.deadline=s->d; s->w.payload=s->p; s->w.next=s->n;
    s->w.prev=s->prev; s->w.where=s->where; s->w.generation=s->gen;
}
static void start(State* s) {
    memset(s,0,sizeof(*s));
    OresTimerWheelStorage storage={CAP,s->d,s->p,s->n,s->prev,s->where,s->gen};
    CHECK(ores_timer_wheel_init_with_storage(&s->w,storage,1,0));
}
static void audit(State* s) {
    unsigned seen[CAP]={0}, active=0, free_count=0, retired=0, logical=0;
    uint64_t bits[ORES_TIMER_WHEEL_LEVELS]={0};
    for (int l=0;l<ORES_TIMER_WHEEL_LISTS;++l) {
        int32_t last=-1;
        for (int32_t i=s->w.head[l];i!=-1;i=s->n[i]) {
            CHECK(i>=0 && i<CAP && !seen[i]++);
            CHECK(s->where[i]==l && s->prev[i]==last && s->gen[i]!=0);
            CHECK(s->p[i]<s->used && s->live[s->p[i]]);
            CHECK(s->handles[s->p[i]]==(((uint64_t)s->gen[i]<<32)|(uint64_t)(i+1)));
            CHECK(s->d[i]==s->deadlines[s->p[i]]);
            last=i; ++active;
        }
        CHECK(s->w.tail[l]==last);
        if (last!=-1 && l<ORES_TIMER_WHEEL_LEVELS*ORES_TIMER_WHEEL_SLOTS)
            bits[l/64]|=UINT64_C(1)<<(l%64);
    }
    CHECK(!memcmp(bits,s->w.occupancy,sizeof(bits)));
    for (int32_t i=s->w.free_head;i!=-1;i=s->n[i]) {
        CHECK(i>=0 && i<CAP && !seen[i]++ && s->where[i]==-1 && s->gen[i]!=0);
        ++free_count;
    }
    for (unsigned i=0;i<CAP;++i) {
        if (!seen[i]) { CHECK(s->gen[i]==0 && s->where[i]==-1 && s->n[i]==-1); ++retired; }
    }
    uint64_t earliest=UINT64_MAX;
    for (unsigned i=0;i<s->used;++i) {
        CHECK(ores_timer_wheel_is_live(&s->w,s->handles[i])==(s->live[i]!=0));
        if(s->live[i]) { ++logical; if(s->deadlines[i]<earliest) earliest=s->deadlines[i]; }
    }
    CHECK(active==logical && active==s->w.size && active+free_count+retired==CAP);
    CHECK(s->w.now_ns==s->now);
    const uint64_t next=ores_timer_wheel_next_deadline_ns(&s->w);
    CHECK(logical ? next!=UINT64_MAX && next<=(earliest>s->now?earliest:s->now) : next==UINT64_MAX);
}
static void step(State* s,unsigned event) {
    if (event<3) {
        unsigned id=s->used++;
        uint64_t d=event==0?s->now:event==1?s->now+1:s->now+64;
        unsigned count=0;for(unsigned i=0;i<id;++i) count+=s->live[i];
        uint64_t h=ores_timer_wheel_arm(&s->w,d,id);
        CHECK((h!=0)==(count<CAP));
        if(h) for(unsigned i=0;i<id;++i) CHECK(s->handles[i]!=h);
        s->handles[id]=h;s->deadlines[id]=d;s->live[id]=(h!=0);
    } else if(event<5) {
        unsigned id=event==3?0:(s->used?s->used-1:0);
        CHECK(ores_timer_wheel_cancel(&s->w,s->handles[id])==(s->live[id]!=0));
        s->live[id]=0;
    } else {
        const uint64_t sample=event==5?0:event==6?s->now+1:s->now+64;
        const size_t budget=event==7?0:event==8?CAP:1;
        if(sample>s->now)s->now=sample;
        unsigned due=0;for(unsigned i=0;i<s->used;++i)if(s->live[i]&&s->deadlines[i]<=s->now)++due;
        OresTimerExpired out[CAP];
        size_t n=ores_timer_wheel_poll(&s->w,sample,out,budget);
        CHECK(n==(due<budget?due:budget));
        for(size_t j=0;j<n;++j){uint64_t id=out[j].payload;
            CHECK(id<s->used && s->live[id] && s->deadlines[id]<=s->now);
            CHECK(out[j].handle==s->handles[id] && out[j].deadline_ns==s->deadlines[id]);
            s->live[id]=0;
        }
    }
    audit(s);
}
static void explore(const State* parent,unsigned depth) {
    if(depth==DEPTH){++leaves;return;}
    for(unsigned event=0;event<EVENTS;++event){
        State s=*parent;bind(&s);step(&s,event);++transitions;explore(&s,depth+1);
    }
}
static void boundary(int emit) {
    State s;start(&s);
    /* Test seam: seed one unused slot near exhaustion, rather than wait 2^32 cycles. */
    CHECK(s.w.free_head==0); s.gen[0]=UINT32_MAX-1;
    uint64_t old=ores_timer_wheel_arm(&s.w,1,0);
    CHECK(old==((UINT64_C(0xfffffffe)<<32)|1));
    CHECK(ores_timer_wheel_cancel(&s.w,old));
    uint64_t final=ores_timer_wheel_arm(&s.w,1,1);
    CHECK(final==((UINT64_C(0xffffffff)<<32)|1));
    CHECK(!ores_timer_wheel_cancel(&s.w,old));
    if(emit){OresTimerExpired out;CHECK(ores_timer_wheel_poll(&s.w,1,&out,1)==1&&out.handle==final);}
    else CHECK(ores_timer_wheel_cancel(&s.w,final));
    CHECK(s.gen[0]==0 && s.w.free_head==1 && s.n[0]==-1);
    CHECK(!ores_timer_wheel_is_live(&s.w,final));
    uint64_t other=ores_timer_wheel_arm(&s.w,2,2);CHECK((uint32_t)other==2);
    CHECK(!ores_timer_wheel_arm(&s.w,3,3));
    CHECK(ores_timer_wheel_cancel(&s.w,other));
    CHECK(s.w.size==0 && s.w.free_head==1 && s.gen[0]==0);
    ores_timer_wheel_destroy(&s.w);++boundary_checks;
}
int main(void) {
    State s;start(&s);audit(&s);explore(&s,0);ores_timer_wheel_destroy(&s.w);
    boundary(0);boundary(1);
    CHECK(transitions==597870 && leaves==531441 && boundary_checks==2);
    printf("TIMER_RECORD_REFINEMENT_PASS transitions=%llu leaves=%llu generation_boundaries=%llu\n",transitions,leaves,boundary_checks);
}
