// Diagnostic corruption controls, single-threaded, explicitly test-only access.
#define ATTO_WAKE_DIAGNOSTIC_TEST
#define ATTO_WAKE_LANE_LIBRARY_ONLY
#include "wake_lane_bridge.cpp"
struct WakeDiagnosticTest {
    static void run(){
        BasicWakeLanes<129> q(true);
        auto t=*q.enqueue(0,0);assert(q.claim(t,0)&&q.arm(t)&&q.retire_to_wait(t,0));
        auto v=*q.enqueue(128,0);assert(q.claim(v,0)&&q.arm(v)&&q.retire_to_wait(v,0));
        auto a=*q.enqueue(1,0),b=*q.enqueue(2,0);
        assert(q.wake(t)&&q.wake(v)&&q.invariant());
        assert(q.cursors[0].remove(128)&&!q.invariant());
        assert(q.cursors[0].insert(128)&&q.invariant());
        assert(q.cursors[0].insert(64)&&!q.invariant());
        assert(q.cursors[0].remove(64)&&q.invariant());
        ++q.slots[0].gen;assert(!q.invariant());--q.slots[0].gen;
        q.slots[0].lane=1;assert(!q.invariant());q.slots[0].lane=0;
        q.slots[0].phase=q.running;assert(!q.invariant());q.slots[0].phase=q.pending;
        q.slots[0].notified=false;assert(!q.invariant());q.slots[0].notified=true;
        assert(q.q.cancel(a));q.slots[1].phase=q.idle;assert(!q.invariant());
        assert(q.service_pending(0,1)&&q.invariant());
        assert(q.cancel(b)&&q.invariant());
        auto n=*q.ready_ticket(0),m=*q.ready_ticket(128);
        assert(q.claim(n,0)&&q.complete(n,0)&&q.claim(m,0)&&q.complete(m,0)&&q.invariant());
    }
};
int main(){WakeDiagnosticTest::run();std::cout<<"WAKE_DIAGNOSTIC_PASS corruptions=7\n";}
