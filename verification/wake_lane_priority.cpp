// Same-lane arrival/transfer versus capacity release, serialized reference gate.
#define ATTO_WAKE_LANE_LIBRARY_ONLY
#include "wake_lane_bridge.cpp"

int main(){
    using T=WakeLanes::Ticket;
    WakeLanes q(true);
    constexpr unsigned rounds=2000;
    T blocker{},other{},waiting{},incoming{};
    std::barrier gate(4);
    std::thread release([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();assert(q.cancel(blocker));gate.arrive_and_wait();}});
    std::thread arrive([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();assert(!q.enqueue(4,0));gate.arrive_and_wait();}});
    std::thread transfer([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();assert(!q.transfer(incoming,1,0));gate.arrive_and_wait();}});
    for(unsigned i=0;i<rounds;++i){
        waiting=*q.enqueue(0,0);assert(q.claim(waiting,0)&&q.arm(waiting)&&q.retire_to_wait(waiting,0));
        blocker=*q.enqueue(1,0);other=*q.enqueue(2,0);incoming=*q.enqueue(3,1);
        assert(q.wake(waiting)&&!q.ready_ticket(0));
        gate.arrive_and_wait();gate.arrive_and_wait();
        auto r=q.ready_ticket(0);assert(r&&r->gen==waiting.gen+1&&!q.ready_ticket(4));
        assert(q.claim(other,0)&&q.complete(other,0)&&q.claim(*r,0)&&q.complete(*r,0));
        assert(q.claim(incoming,1)&&q.complete(incoming,1)&&q.invariant());
    }
    release.join();arrive.join();transfer.join();
    std::cout<<"WAKE_PRIORITY_PASS rounds=2000 competing_calls=6000\n";
}
