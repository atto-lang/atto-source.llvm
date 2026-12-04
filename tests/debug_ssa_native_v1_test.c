#include "DebugDetachedRenderV1.h"
#include <assert.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* Test-only host binding, not a production guest-callable import. */
extern int64_t dbg_nested(void), dbg_branch(int32_t), dbg_checked_add(int64_t,int64_t);
extern int32_t dbg_bool(int32_t);
extern void dbg_location(void);
static AttoDbgImagePort port;
static bool authorized, trap_probe;
static unsigned evaluations, attempts;
static const AttoDbgSite sites[] = {
    {2,34,ATTO_DBG_INT,"main.atto","20 + 1"},
    {2,10,ATTO_DBG_INT,"main.atto","expand! dbg(syntax expr 20 + 1) * 2"},
    {3,3,ATTO_DBG_LOCATION,"main.atto",""},
    {4,17,ATTO_DBG_INT,"main.atto","7"},
    {5,10,ATTO_DBG_INT,"main.atto","a + b"},
    {6,10,ATTO_DBG_BOOL,"main.atto","input"}
};
void debug_emit(uint32_t site, uint32_t kind, uint64_t bits) {
    if (trap_probe) _Exit(99); /* Any success emission before overflow is a failure. */
    ++attempts;
    assert(kind <= UINT8_MAX);
    AttoDbgResult r = atto_dbg_image_offer(&port,1,authorized,(AttoDbgRecord){bits,site,(uint8_t)kind});
    assert(r==ATTO_DBG_OK || r==ATTO_DBG_DROP || r==ATTO_DBG_CLOSED);
}
int64_t test_operand(int64_t v) { ++evaluations; return v; }
static void record(const char *expected) {
    AttoDbgDetached d; char out[ATTO_DBG_RENDER_LIMIT]; size_t len=0;
    assert(atto_dbg_image_poll(&port,&d)==ATTO_DBG_OK);
    assert(atto_dbg_render_detached(&d,out,sizeof out,&len));
    assert(len==strlen(expected) && !memcmp(out,expected,len));
}
static void empty(void) { AttoDbgDetached d; assert(atto_dbg_image_poll(&port,&d)==ATTO_DBG_DROP); }
int main(void) {
    assert(atto_dbg_image_init(&port,1,2,sites,6,true)); authorized=true;
    assert(dbg_nested()==42 && evaluations==1 && attempts==2);
    record("[main.atto:2:34] 20 + 1 = 21\n");
    record("[main.atto:2:10] expand! dbg(syntax expr 20 + 1) * 2 = 42\n"); empty();
    assert(dbg_branch(0)==42 && evaluations==1 && attempts==2); empty();
    assert(dbg_branch(1)==7 && evaluations==2 && attempts==3); record("[main.atto:4:17] 7 = 7\n");
    dbg_location(); record("[main.atto:3:3]\n");
    assert(dbg_checked_add(INT64_MIN,0)==INT64_MIN); record("[main.atto:5:10] a + b = -9223372036854775808\n");
    assert(dbg_bool(0)==0 && dbg_bool(9)==1); record("[main.atto:6:10] input = false\n"); record("[main.atto:6:10] input = true\n");
    for(unsigned i=0;i<2;++i) {
        pid_t pid=fork(); assert(pid>=0);
        if(!pid) { trap_probe=true; (void)dbg_checked_add(i?INT64_MIN:INT64_MAX,i?-1:1); _Exit(98); }
        int status; assert(waitpid(pid,&status,0)==pid && WIFSIGNALED(status));
        assert(WTERMSIG(status)==SIGILL || WTERMSIG(status)==SIGTRAP);
    }
    empty();
    authorized=false; unsigned prior=attempts;
    assert(dbg_nested()==42 && evaluations==3 && attempts==prior+2); empty();
    authorized=true; dbg_location(); dbg_location(); prior=attempts;
    assert(dbg_nested()==42 && evaluations==4 && attempts==prior+2);
    record("[main.atto:3:3]\n"); record("[main.atto:3:3]\n"); empty();
    assert(atto_dbg_image_close(&port)==ATTO_DBG_OK); prior=attempts;
    assert(dbg_nested()==42 && evaluations==5 && attempts==prior+2);
    AttoDbgDetached d; assert(atto_dbg_image_poll(&port,&d)==ATTO_DBG_CLOSED);
    puts("native SSA witness: nested, once-only, branches, traps, scalar width, denied/full/closed PASS");
}
