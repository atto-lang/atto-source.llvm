#include "oreslang/runtime/OresTaskBoundStateRegion.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); abort(); } } while (0)
static ores_state_task_identity task(uint64_t execution) {
    ores_state_task_identity t = {.logical={1, execution}, .handle={1, (uint32_t)execution}};
    return t;
}
int main(void) {
    ores_task_bound_state_region r = ORES_TASK_BOUND_STATE_REGION_INIT(17, 1);
    ores_task_bound_state_region other = ORES_TASK_BOUND_STATE_REGION_INIT(18, 1);
    ores_state_task_identity a=task(1), b=task(2), c=task(3), d=task(4);
    ores_std_sync_result x=ores_state_region_request(&r,a,ORES_STD_READ);
    ores_std_sync_result y=ores_state_region_request(&r,b,ORES_STD_READ);
    CHECK(x.code==ORES_STD_SYNC_GRANTED && y.code==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_request(&r,a,ORES_STD_READ).code==ORES_STD_SYNC_INVALID);
    CHECK(ores_state_region_request(&r,a,ORES_STD_WRITE).code==ORES_STD_SYNC_INVALID);
    CHECK(ores_state_region_start(&r,b,x.ticket)==ORES_STD_SYNC_INVALID);
    CHECK(ores_state_region_start(&other,a,x.ticket)==ORES_STD_SYNC_STALE);
    CHECK(ores_state_region_start(&r,a,x.ticket)==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_start(&r,b,y.ticket)==ORES_STD_SYNC_GRANTED);
    ores_std_sync_result w=ores_state_region_request(&r,c,ORES_STD_WRITE);
    CHECK(w.code==ORES_STD_SYNC_QUEUED);
    CHECK(ores_state_region_request(&r,c,ORES_STD_READ).code==ORES_STD_SYNC_INVALID);
    ores_std_sync_result later=ores_state_region_request(&r,d,ORES_STD_READ);
    CHECK(later.code==ORES_STD_SYNC_QUEUED);
    CHECK(ores_state_region_release(&r,b,x.ticket).code==ORES_STD_SYNC_INVALID);
    CHECK(ores_state_region_release(&r,a,x.ticket).code==ORES_STD_SYNC_EXECUTING);
    CHECK(ores_state_region_ready_to_suspend(&r,a,x.ticket)==ORES_STD_SYNC_EXECUTING);
    CHECK(ores_state_region_end(&r,a,x.ticket)==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_release(&r,a,x.ticket).admitted_count==0);
    CHECK(ores_state_region_end(&r,b,y.ticket)==ORES_STD_SYNC_GRANTED);
    ores_std_sync_result wake=ores_state_region_release(&r,b,y.ticket);
    CHECK(wake.code==ORES_STD_SYNC_GRANTED && wake.admitted_count==1);
    CHECK(ores_state_region_ticket_equal(wake.admitted[0],w.ticket));
    CHECK(ores_state_region_start(&r,c,w.ticket)==ORES_STD_SYNC_GRANTED);
    ores_std_sync_result stop=ores_state_region_seal(&r);
    CHECK(stop.code==ORES_STD_SYNC_GRANTED && stop.failed_count==1);
    CHECK(ores_state_region_ticket_equal(stop.failed[0],later.ticket));
    CHECK(ores_state_region_request(&r,a,ORES_STD_READ).code==ORES_STD_SYNC_CLOSED);
    CHECK(ores_state_region_start(&r,d,later.ticket)==ORES_STD_SYNC_STALE);
    CHECK(ores_state_region_ticket_retired(&r,later.ticket)==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_ticket_retired(&r,w.ticket)==ORES_STD_SYNC_EXECUTING);
    CHECK(ores_state_region_quiescent(&r)==ORES_STD_SYNC_EXECUTING);
    CHECK(ores_state_region_release(&r,c,w.ticket).code==ORES_STD_SYNC_EXECUTING);
    CHECK(ores_state_region_end(&r,c,w.ticket)==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_quiescent(&r)==ORES_STD_SYNC_EXECUTING);
    CHECK(ores_state_region_release(&r,c,w.ticket).code==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_quiescent(&r)==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_ticket_retired(&r,w.ticket)==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_release(&r,c,w.ticket).code==ORES_STD_SYNC_STALE);
    ores_std_ticket fabricated=w.ticket; fabricated.sequence=UINT64_MAX;
    CHECK(ores_state_region_ticket_retired(&r,fabricated)==ORES_STD_SYNC_INVALID);
    /* Force the native writer epoch to its terminal value in an otherwise
       fresh gate, to exercise promotion failure rather than waiting billions
       of iterations. Both failed waiter bindings must be cleared. */
    ores_task_bound_state_region exhausted = ORES_TASK_BOUND_STATE_REGION_INIT(19, 1);
    exhausted.gate.rw.issued_writers=ORES_CORE_RW_MAX_READERS;
    x=ores_state_region_request(&exhausted,a,ORES_STD_READ);
    w=ores_state_region_request(&exhausted,b,ORES_STD_WRITE);
    later=ores_state_region_request(&exhausted,c,ORES_STD_READ);
    CHECK(x.code==ORES_STD_SYNC_GRANTED && w.code==ORES_STD_SYNC_QUEUED && later.code==ORES_STD_SYNC_QUEUED);
    wake=ores_state_region_release(&exhausted,a,x.ticket);
    CHECK(wake.code==ORES_STD_SYNC_GRANTED && wake.failed_count==2);
    CHECK(ores_state_region_ticket_retired(&exhausted,w.ticket)==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_ticket_retired(&exhausted,later.ticket)==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_seal(&exhausted).code==ORES_STD_SYNC_GRANTED);
    CHECK(ores_state_region_quiescent(&exhausted)==ORES_STD_SYNC_GRANTED);
    puts("TASK_BOUND_STATE_REGION_RECOVERY=PASS");
    return 0;
}
