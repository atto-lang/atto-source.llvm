// Dense integrated pending admission across word boundaries and four lanes.
#define ATTO_WAKE_LANE_LIBRARY_ONLY
#include "wake_lane_bridge.cpp"
#include <memory>
#include <chrono>

template<unsigned A> unsigned drain(){
    static_assert(A%4==0 && A>=64);
    auto owner=std::make_unique<BasicWakeLanes<A>>(true);auto& q=*owner;
    using T=typename BasicWakeLanes<A>::Ticket;
    constexpr unsigned group=A/4,waiters=group-2;
    std::array<T,A> tickets{};
    std::barrier gate(5);
    std::array<std::thread,4> workers;
    std::array<unsigned,4> counts{};
    for(unsigned lane=0;lane<4;++lane)workers[lane]=std::thread([&,lane]{
        const unsigned base=lane*group;
        for(unsigned i=0;i<waiters;++i){
            auto t=q.enqueue(base+i,lane);assert(t&&q.claim(*t,lane)&&q.arm(*t)&&q.retire_to_wait(*t,lane));tickets[base+i]=*t;
        }
        auto a=q.enqueue(base+waiters,lane),b=q.enqueue(base+waiters+1,lane);assert(a&&b);
        for(unsigned i=waiters;i>0;--i)assert(q.wake(tickets[base+i-1]));
        for(unsigned i=0;i<waiters;++i)assert(!q.ready_ticket(base+i));
        gate.arrive_and_wait();gate.arrive_and_wait();
        // Cancel every seventh pending waiter, leaving all other generations intact.
        for(unsigned i=0;i<waiters;i+=7)assert(q.cancel(tickets[base+i]));
        assert(!q.service_pending(lane,1)&&q.cancel(*a));
        assert(q.claim(*b,lane)&&q.complete(*b,lane));
        for(unsigned i=0;i<waiters;++i){
            auto n=q.ready_ticket(base+i);
            if(i%7==0){assert(!n);continue;}
            assert(n&&n->gen==tickets[base+i].gen+1&&!q.wake(tickets[base+i]));
            assert(q.claim(*n,lane)&&q.complete(*n,lane));++counts[lane];
        }
        assert(!q.service_pending(lane,1));
        // Reuse a cancelled actor in the other lane of its domain after drain.
        gate.arrive_and_wait();gate.arrive_and_wait();
        auto fresh=q.enqueue(base,lane^1u);assert(fresh&&fresh->gen==tickets[base].gen+1);
        assert(!q.cancel(tickets[base])&&q.cancel(*fresh));
    });
    gate.arrive_and_wait();assert(q.invariant());gate.arrive_and_wait();
    gate.arrive_and_wait();assert(q.invariant());gate.arrive_and_wait();
    for(auto& t:workers)t.join();
    assert(q.invariant());
    unsigned sum=0;for(auto n:counts)sum+=n;
    assert(sum==4*(waiters-(waiters+6)/7));return sum;
}
int main(){
    unsigned total=0;
    for(unsigned rep=0;rep<5;++rep){
        total+=drain<64>();total+=drain<256>();total+=drain<1024>();total+=drain<4096>();
    }
    std::cout<<"WAKE_SCALE_PASS scenarios=20 readmissions="<<total<<'\n';
}
