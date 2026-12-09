// Exercise independent admission domains and stale generations after reuse.
#define ATTO_WAKE_LANE_LIBRARY_ONLY
#include "wake_lane_bridge.cpp"
int main(){
    WakeLanes q(true);
    constexpr unsigned rounds=2000;
    std::barrier gate(3);
    std::array<std::thread,2> workers;
    for(unsigned d=0;d<2;++d)workers[d]=std::thread([&,d]{
        unsigned id=d*4,lane=d*2;
        for(unsigned i=0;i<rounds;++i){
            auto t=*q.enqueue(id,lane);assert(q.claim(t,lane)&&q.arm(t)&&q.retire_to_wait(t,lane));
            auto a=*q.enqueue(id+1,lane),b=*q.enqueue(id+2,lane);
            assert(q.wake(t)&&!q.ready_ticket(id));
            gate.arrive_and_wait();
            assert(!q.transfer(b,lane,2-lane));
            assert(q.cancel(a));
            auto n=q.ready_ticket(id);assert(n&&n->gen==t.gen+1);
            assert(q.claim(b,lane)&&q.complete(b,lane));
            assert(q.transfer(*n,lane,lane+1)&&q.claim(*n,lane+1)&&q.complete(*n,lane+1));
            assert(!q.cancel(t)&&!q.wake(t));
            gate.arrive_and_wait();
        }
    });
    for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();assert(q.invariant());gate.arrive_and_wait();}
    for(auto& w:workers)w.join();
    auto old=*q.enqueue(0,0);assert(q.cancel(old));
    auto fresh=*q.enqueue(0,2);assert(fresh.gen==old.gen+1&&!q.cancel(old)&&!q.wake(old));
    assert(q.claim(fresh,2)&&q.complete(fresh,2)&&q.invariant());
    std::cout<<"WAKE_DOMAIN_PASS rounds=2000 domain_cycles=4000\n";
}
