// Same-generation lane changes must not invalidate a ticket-only cancellation.
#define ATTO_WAKE_LANE_LIBRARY_ONLY
#include "wake_lane_bridge.cpp"
int main(){
    WakeLanes q(true);
    using T=WakeLanes::Ticket;
    constexpr unsigned rounds=2000;
    T ticket{};
    std::barrier gate(3);
    std::thread mover([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();q.transfer(ticket,0,1);q.transfer(ticket,1,0);gate.arrive_and_wait();}});
    std::thread canceller([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();assert(q.cancel(ticket));gate.arrive_and_wait();}});
    for(unsigned i=0;i<rounds;++i){ticket=*q.enqueue(0,0);gate.arrive_and_wait();gate.arrive_and_wait();assert(!q.ready_ticket(0)&&q.invariant());}
    mover.join();canceller.join();
    // Distinct lanes in the same domain each release capacity and readmit.
    std::barrier two(3);
    std::array<std::thread,2> workers;
    for(unsigned lane=0;lane<2;++lane)workers[lane]=std::thread([&,lane]{
        const unsigned id=lane*4;
        for(unsigned i=0;i<rounds;++i){
            auto t=*q.enqueue(id,lane);assert(q.claim(t,lane)&&q.arm(t)&&q.retire_to_wait(t,lane));
            auto a=*q.enqueue(id+1,lane),b=*q.enqueue(id+2,lane);
            assert(q.wake(t)&&!q.ready_ticket(id));
            two.arrive_and_wait();
            assert(q.cancel(a));auto n=q.ready_ticket(id);assert(n&&n->gen==t.gen+1);
            assert(q.claim(b,lane)&&q.complete(b,lane)&&q.claim(*n,lane)&&q.complete(*n,lane));
            two.arrive_and_wait();
        }
    });
    for(unsigned i=0;i<rounds;++i){two.arrive_and_wait();assert(q.invariant());two.arrive_and_wait();}
    for(auto& w:workers)w.join();
    assert(q.invariant());
    std::cout<<"WAKE_TRANSACTION_PASS cancel_races=2000 lane_cycles=4000\n";
}
