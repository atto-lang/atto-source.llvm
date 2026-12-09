// Capacity-release retry of latched notifications in the trusted host adapter.
#define ATTO_WAKE_LANE_LIBRARY_ONLY
#include "wake_lane_bridge.cpp"

int main(){
    using T=WakeLanes::Ticket;
    WakeLanes q(true);
    constexpr unsigned rounds=2000;
    for(unsigned round=0;round<rounds;++round){
        std::array<T,6> parked{};
        for(unsigned id=0;id<6;++id){
            parked[id]=*q.enqueue(id,0);
            assert(q.claim(parked[id],0)&&q.arm(parked[id])&&q.retire_to_wait(parked[id],0));
        }
        auto a=*q.enqueue(6,0),b=*q.enqueue(7,0);
        for(auto t:parked){assert(q.wake(t)&&!q.ready_ticket(t.actor));}
        assert(!q.service_pending(0,0)&&!q.service_pending(4,8));
        assert(!q.service_pending(0,8));
        assert(q.cancel(a)); // one vacancy, one admission
        unsigned ready=0;for(auto t:parked)ready+=q.ready_ticket(t.actor).has_value();
        assert(ready==1);
        assert(q.claim(b,0)&&q.complete(b,0)); // another vacancy
        std::array<bool,6> seen{};
        for(unsigned count=0;count<6;++count){
            bool claimed=false;
            for(auto t:parked){
                auto n=q.ready_ticket(t.actor);
                if(n&&q.claim(*n,0)){
                    assert(!seen[t.actor]&&n->gen==t.gen+1&&!q.wake(t));
                    seen[t.actor]=true;assert(q.complete(*n,0));claimed=true;break;
                }
            }
            assert(claimed&&q.invariant());
        }
        for(bool v:seen)assert(v);
    }
    // Two simultaneous releases, separate ready blockers, two pending actors.
    std::array<T,2> blockers{};
    std::barrier gate(3);
    std::thread a([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();assert(q.cancel(blockers[0]));gate.arrive_and_wait();}});
    std::thread b([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();assert(q.cancel(blockers[1]));gate.arrive_and_wait();}});
    for(unsigned i=0;i<rounds;++i){
        std::array<T,2> parked{};
        for(unsigned id=0;id<2;++id){parked[id]=*q.enqueue(id,0);assert(q.claim(parked[id],0)&&q.arm(parked[id])&&q.retire_to_wait(parked[id],0));}
        blockers={*q.enqueue(6,0),*q.enqueue(7,0)};
        for(auto t:parked)assert(q.wake(t)&&!q.ready_ticket(t.actor));
        gate.arrive_and_wait();gate.arrive_and_wait();
        for(auto t:parked){auto n=q.ready_ticket(t.actor);assert(n&&n->gen==t.gen+1&&q.cancel(*n));}
        assert(q.invariant());
    }
    a.join();b.join();
    // Transfer out of a full lane also releases capacity.
    auto t=*q.enqueue(0,0);assert(q.claim(t,0)&&q.arm(t)&&q.retire_to_wait(t,0));
    auto x=*q.enqueue(1,0),y=*q.enqueue(2,0);
    assert(q.wake(t)&&!q.ready_ticket(0)&&q.transfer(y,0,1));
    auto n=q.ready_ticket(0);assert(n&&n->gen==t.gen+1);
    assert(q.cancel(x)&&q.cancel(y)&&q.cancel(*n)&&q.invariant());
    std::cout<<"WAKE_RETRY_PASS drained=2000 dual_release=2000 transfer=1\n";
}
