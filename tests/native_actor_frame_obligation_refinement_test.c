/* Bounded refinement of the actual trusted-host aggregate obligation ABI.
 * No compiler capture destruction, external loan counting, or scheduler authentication. */
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"trace=%u step=%u line=%d: %s\n",trace,step,__LINE__,#x); abort(); } } while(0)
static unsigned trace,step;
enum { ACTIONS=12, STEPS=5, HISTORIES=248832 };
int main(void) {
    unsigned long long transitions=0, blocked_cancel=0, accepted_cancel=0, replay=0;
    for(trace=0;trace<HISTORIES;++trace) {
        OresNativeActorLogicalFramesV1 *s=ores_logical_frames_v1_open(7,1,1,2,16);
        OresLogicalTurnV1 t={0};
        OresLogicalFrameV1 f[2]={0};
        OresLogicalFrameObligationV1 live[2][2]={0},stale[2][2]={0};
        unsigned held[2][2]={{0}},depth=2,active=1,parked=0,code=trace;
        uint64_t last_ticket=0;
        step=0;CHECK(s);CHECK(ores_logical_frames_v1_begin(s,7,1,&t));
        for(unsigned d=0;d<2;++d) {
            uint32_t v=100+d;
            CHECK(ores_logical_frames_v1_push(s,t,&f[d]));
            CHECK(ores_logical_frames_v1_write(s,f[d],0,&v,sizeof v));
        }
        for(step=0;step<STEPS;++step) {
            unsigned op=code%ACTIONS;code/=ACTIONS;
            if(op<8) {
                unsigned d=op/4,k=(op/2)%2;
                int bound=active&&!parked&&d<depth;
                if(op%2==0) {
                    OresLogicalFrameObligationV1 out={0};out.ticket=UINT64_MAX;
                    int ok=bound&&!held[d][k];
                    CHECK(ores_logical_frames_v1_retain(s,f[d],(OresLogicalFrameObligationKindV1)(k+1),&out)==ok);
                    if(ok) {
                        CHECK(out.ticket>last_ticket&&out.ticket!=UINT64_MAX);
                        last_ticket=out.ticket;live[d][k]=out;held[d][k]=1;
                    } else CHECK(out.ticket==UINT64_MAX);
                } else {
                    int ok=bound&&held[d][k];
                    CHECK(ores_logical_frames_v1_release(s,live[d][k])==ok);
                    if(ok){stale[d][k]=live[d][k];held[d][k]=0;}
                }
            } else if(op==8) {
                unsigned d=depth?depth-1:0;
                int ok=active&&!parked&&depth&&!held[d][0]&&!held[d][1];
                CHECK(ores_logical_frames_v1_pop(s,f[d])==ok);
                if(ok)--depth;
            } else if(op==9) {
                int busy=0;
                for(unsigned d=0;d<depth;++d)busy|=held[d][0]|held[d][1];
                int ok=active&&!parked&&!busy;
                CHECK(ores_logical_frames_v1_cancel(s,t)==ok);
                if(ok){active=0;depth=0;++accepted_cancel;}
                else if(active&&!parked&&busy)++blocked_cancel;
            } else if(op==10) {
                int ok=active;
                if(parked)CHECK(ores_logical_frames_v1_claim_parked(s,t)==ok);
                else CHECK(ores_logical_frames_v1_park(s,t)==ok);
                if(ok)parked=!parked;
            } else {
                for(unsigned d=0;d<2;++d)for(unsigned k=0;k<2;++k)
                    if(stale[d][k].ticket){CHECK(!ores_logical_frames_v1_release(s,stale[d][k]));++replay;}
            }
            /* Denied retirement cannot partially scrub live frame contents. */
            for(unsigned d=0;d<2;++d) {
                uint32_t v=UINT32_MAX;
                int ok=active&&!parked&&d<depth;
                CHECK(ores_logical_frames_v1_read(s,f[d],0,&v,sizeof v)==ok);
                CHECK(v==(ok?100+d:UINT32_MAX));
            }
            ++transitions;
        }
        if(active) {
            if(parked)CHECK(ores_logical_frames_v1_claim_parked(s,t));
            for(unsigned d=0;d<depth;++d)for(unsigned k=0;k<2;++k)
                if(held[d][k])CHECK(ores_logical_frames_v1_release(s,live[d][k]));
            CHECK(ores_logical_frames_v1_cancel(s,t));
        }
        /* Reuse the same physical slot; all original tokens stay invalid. */
        OresLogicalTurnV1 next={0};OresLogicalFrameV1 fresh={0};
        CHECK(ores_logical_frames_v1_begin(s,7,1,&next));
        CHECK(next.slot==t.slot&&next.generation>t.generation);
        CHECK(ores_logical_frames_v1_push(s,next,&fresh));
        uint32_t v=UINT32_MAX;
        CHECK(ores_logical_frames_v1_read(s,fresh,0,&v,sizeof v)&&v==0);
        for(unsigned d=0;d<2;++d) {
            CHECK(!ores_logical_frames_v1_read(s,f[d],0,&v,sizeof v));
            for(unsigned k=0;k<2;++k)CHECK(!ores_logical_frames_v1_release(s,live[d][k]));
        }
        CHECK(ores_logical_frames_v1_pop(s,fresh));
        CHECK(ores_logical_frames_v1_end(s,next));
        CHECK(ores_logical_frames_v1_close(s));
    }
    CHECK(transitions==1244160&&blocked_cancel&&accepted_cancel&&replay);
    printf("FRAME_OBLIGATION_REFINEMENT_PASS histories=%u transitions=%llu blocked_cancel=%llu accepted_cancel=%llu stale_replays=%llu\n",HISTORIES,transitions,blocked_cancel,accepted_cancel,replay);
    return 0;
}
