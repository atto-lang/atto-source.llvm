// Pending membership, circular service order, cancellation and reuse.
#define ATTO_WAKE_LANE_LIBRARY_ONLY
#include "wake_lane_bridge.cpp"
int main(){
    WakeLanes q(true);
    constexpr unsigned rounds=2000;
    for(unsigned i=0;i<rounds;++i){
        const unsigned lane=(i%2)*2;
        std::array<WakeLanes::Ticket,6> t{};
        for(unsigned id=0;id<6;++id){
            t[id]=*q.enqueue(id,lane);
            assert(q.claim(t[id],lane)&&q.arm(t[id])&&q.retire_to_wait(t[id],lane));
        }
        auto a=*q.enqueue(6,lane),b=*q.enqueue(7,lane);
        for(unsigned id=6;id>0;--id){assert(q.wake(t[id-1])&&q.invariant());}
        assert(!q.service_pending(lane,0)&&!q.service_pending(lane,1)&&q.invariant());
        // Cancel an indexed waiter, reuse its slot in the other domain.
        assert(q.cancel(t[2])&&q.invariant());
        auto fresh=*q.enqueue(2,2-lane);assert(fresh.gen==t[2].gen+1);
        assert(!q.retry(t[2])&&!q.wake(t[2])&&q.invariant());
        assert(q.cancel(a)&&q.claim(b,lane)&&q.complete(b,lane));
        std::array<bool,6> seen{};
        for(unsigned count=0;count<5;++count){
            bool progress=false;
            for(unsigned id=0;id<6;++id){
                auto n=q.ready_ticket(id);
                if(id!=2&&n&&q.claim(*n,lane)){
                    assert(!seen[id]&&n->gen==t[id].gen+1);
                    seen[id]=true;assert(q.complete(*n,lane));progress=true;break;
                }
            }
            assert(progress&&q.invariant());
        }
        for(unsigned id=0;id<6;++id)assert(seen[id]==(id!=2));
        assert(!q.service_pending(lane,1)&&q.claim(fresh,2-lane)&&q.complete(fresh,2-lane)&&q.invariant());
    }
    std::cout<<"WAKE_INDEX_PASS rounds=2000 readmissions=10000\n";
}
