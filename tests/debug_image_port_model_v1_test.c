#include "DebugImagePortV1.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Exhaustively replay 8^5 operation words for two capacities and both
 * admission policies. The independent oracle stores values, not slots. */
static unsigned long traces, transitions;
static const AttoDbgSite site = {1,2,ATTO_DBG_INT,"main.atto","42"};
static void replay(unsigned word, unsigned capacity, bool enabled) {
    AttoDbgImagePort p[2];
    bool closed[2] = {false,false};
    unsigned count[2] = {0,0};
    uint64_t fifo[2][2] = {{0}};
    AttoDbgDetached saved[5]; unsigned saved_count = 0;
    uint64_t expected_epoch[5], expected_bits[5];
    for (unsigned i=0;i<2;++i) assert(atto_dbg_image_init(&p[i],i+1,capacity,&site,1,enabled));
    for (unsigned step=0;step<5;++step) {
        unsigned op=word%8; word/=8; ++transitions;
        unsigned image=op%2; unsigned action=op/2;
        AttoDbgResult actual, expected;
        if (action<=1) {
            uint64_t epoch=action==0?image+1:2-image;
            uint64_t bits=UINT64_MAX-step;
            expected=closed[image]?ATTO_DBG_CLOSED:action==1?ATTO_DBG_INVALID:enabled&&count[image]<capacity?ATTO_DBG_OK:ATTO_DBG_DROP;
            actual=atto_dbg_image_offer(&p[image],epoch,true,(AttoDbgRecord){bits,0,ATTO_DBG_INT});
            assert(actual==expected);
            if(actual==ATTO_DBG_OK) fifo[image][count[image]++]=bits;
        } else if(action==2) {
            AttoDbgDetached out;
            expected=closed[image]?ATTO_DBG_CLOSED:count[image]?ATTO_DBG_OK:ATTO_DBG_DROP;
            actual=atto_dbg_image_poll(&p[image],&out); assert(actual==expected);
            if(actual==ATTO_DBG_OK) {
                expected_epoch[saved_count]=image+1;
                expected_bits[saved_count]=fifo[image][0]; saved[saved_count++]=out;
                if(count[image]==2) fifo[image][0]=fifo[image][1];
                --count[image];
            }
        } else {
            assert(atto_dbg_image_close(&p[image])==ATTO_DBG_OK); closed[image]=true; count[image]=0;
        }
        for(unsigned i=0;i<2;++i) {
            assert(p[i].closed==closed[i] && p[i].queue.size==count[i]);
            if(closed[i]) assert(!p[i].count&&!p[i].image_epoch);
        }
        for(unsigned i=0;i<saved_count;++i) {
            assert(saved[i].image_epoch==expected_epoch[i] && saved[i].record.bits==expected_bits[i]);
            assert(saved[i].record.kind==ATTO_DBG_INT && saved[i].record.site==0);
            assert(saved[i].site.line==1 && saved[i].site.column==2);
            assert(strcmp(saved[i].site.path,"main.atto")==0 && strcmp(saved[i].site.expression,"42")==0);
        }
    }
    for(unsigned i=0;i<2;++i) assert(atto_dbg_image_close(&p[i])==ATTO_DBG_OK);
    ++traces;
}
int main(void) {
    for(unsigned cap=1;cap<=2;++cap) for(unsigned enabled=0;enabled<=1;++enabled)
        for(unsigned w=0;w<32768;++w) replay(w,cap,enabled!=0);
    printf("image lifetime oracle: %lu traces, %lu transitions PASS\n",traces,transitions);
}
