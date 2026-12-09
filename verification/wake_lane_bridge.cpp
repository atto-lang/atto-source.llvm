// Trusted host adapter: a wake is a notification, not execution authority.
// Each actor owns one wait per execution generation. Caller must recheck the
// event source after arm; retire only after physical execution has stopped.
#define ATTO_LANE_QUEUE_LIBRARY_ONLY
#include "lane_lock.cpp"
#include <bit>
#include <algorithm>
#include <utility>

class WakeLanes {
public:
    using Ticket=Queues::Ticket;
private:
    enum Phase { idle, ready, running, armed, parked, pending };
    struct Slot {
        std::mutex lock;
        uint64_t gen=0;
        unsigned lane=0;
        Phase phase=idle;
        bool notified=false, cancelled=false;
    };
    std::array<Slot,8> slots{};
    Queues q;
    // Each lane owns its admission gate. Transfers hold both gates in
    // ascending order; release plus pending publication is one transaction.
    std::array<std::mutex,4> admissions{};
    static unsigned domain(unsigned lane) { return lane/2; }
    struct LockedSlot {
        std::unique_lock<std::mutex> lane_guard, slot_guard;
    };
    std::optional<LockedSlot> lock_ticket(Ticket t) {
        if(t.actor>=slots.size())return std::nullopt;
        auto& s=slots[t.actor];
        for(;;){
            unsigned lane;
            {
                std::lock_guard guard(s.lock);
                if(!exact(s,t))return std::nullopt;
                lane=s.lane;
            }
            std::unique_lock lane_guard(admissions[lane]);
            std::unique_lock slot_guard(s.lock);
            if(!exact(s,t))return std::nullopt;
            if(s.lane!=lane)continue; // same generation moved; retry, not reject
            return LockedSlot{std::move(lane_guard),std::move(slot_guard)};
        }
    }
    // Each lane index is protected by its own admission gate.
    // One bit per actor; pending actors cannot migrate or change generation.
    struct PendingIndex { unsigned mask=0, next=0; };
    std::array<PendingIndex,4> cursors{};
    static_assert(std::tuple_size_v<decltype(slots)> < sizeof(unsigned)*8);
    static unsigned bit(unsigned id) { return 1u<<id; }
    void mark_pending(Slot& s,unsigned id) {
        assert(s.notified&&!s.cancelled&&(s.phase==armed||s.phase==parked));
        auto& index=cursors[s.lane];
        assert(!(index.mask&bit(id)));
        index.mask|=bit(id);s.phase=pending;
    }
    void clear_pending(const Slot& s,unsigned id) {
        auto& index=cursors[s.lane];
        assert(s.phase==pending&&(index.mask&bit(id)));
        index.mask&=~bit(id);
    }
    const bool automatic;
    void capacity_released(unsigned lane) {
        if(automatic) service_pending_locked(lane,static_cast<unsigned>(slots.size()));
    }
    static bool exact(const Slot& s,Ticket t) { return t.gen!=0&&s.gen==t.gen; }
    // Under the adapter actor lock, queue operations take their own locks.
    // No path from the private queue back to an adapter lock.
    bool publish(Slot& s,unsigned id) {
        assert(s.phase==pending&&!s.cancelled&&s.notified);
        const auto next=q.enqueue(id,s.lane);
        if(!next)return false; // capacity unavailable; retain notification
        assert(next==s.gen+1);
        clear_pending(s,id);
        s.gen=next;s.phase=ready;s.notified=false;return true;
    }
    // Requires admission gate, no slot lock. A positive budget permits one
    // indexed pending candidate attempt. A full lane keeps its cursor and
    // membership unchanged; no other pending candidate can use that capacity.
    bool service_pending_locked(unsigned lane,unsigned budget) {
        if(lane>=cursors.size()||budget==0)return false;
        auto& c=cursors[lane];
        if(!c.mask)return false;
        const unsigned upper=c.mask&(~0u<<c.next);
        const unsigned id=std::countr_zero(upper?upper:c.mask);
        auto& s=slots[id];std::lock_guard slot_guard(s.lock);
        assert(s.phase==pending&&s.lane==lane&&s.notified&&!s.cancelled);
        if(!publish(s,id))return false;
        c.next=(id+1)%slots.size();return true;
    }
public:
    explicit WakeLanes(bool auto_retry=false):automatic(auto_retry) {}
    bool service_pending(unsigned lane,unsigned budget) {
        if(lane>=cursors.size())return false;
        std::lock_guard admission_guard(admissions[lane]);
        return service_pending_locked(lane,budget);
    }
    std::optional<Ticket> enqueue(unsigned id,unsigned lane) {
        if(lane>=cursors.size())return std::nullopt;
        std::lock_guard admission_guard(admissions[lane]);
        if(id>=slots.size())return std::nullopt;
        auto& s=slots[id];std::lock_guard guard(s.lock);
        if(s.phase!=idle)return std::nullopt;
        auto g=q.enqueue(id,lane);if(!g)return std::nullopt;
        s.gen=g;s.lane=lane;s.phase=ready;s.notified=s.cancelled=false;
        return Ticket{id,g};
    }
    bool claim(Ticket t,unsigned lane) {
        if(lane>=cursors.size())return false;
        std::lock_guard admission_guard(admissions[lane]);
        if(t.actor>=slots.size())return false;
        {
            auto& s=slots[t.actor];std::lock_guard guard(s.lock);
            if(!exact(s,t)||s.phase!=ready||s.lane!=lane||!q.claim(t,lane))return false;
            s.phase=running;
        }
        capacity_released(lane);return true;
    }
    bool transfer(Ticket t,unsigned from,unsigned to) {
        if(from>=cursors.size()||to>=cursors.size()||from==to||domain(from)!=domain(to))return false;
        std::lock_guard low(admissions[std::min(from,to)]);
        std::lock_guard high(admissions[std::max(from,to)]);
        if(t.actor>=slots.size())return false;
        {
            auto& s=slots[t.actor];std::lock_guard guard(s.lock);
            if(!exact(s,t)||s.phase!=ready||s.lane!=from||!q.transfer(t,from,to))return false;
            s.lane=to;
        }
        capacity_released(from);return true;
    }
    bool arm(Ticket t) {
        auto guards=lock_ticket(t);
        if(!guards)return false;
        auto& s=slots[t.actor];
        if(!exact(s,t)||s.phase!=running||s.cancelled||s.gen==UINT64_MAX)return false;
        s.phase=armed;return true;
    }
    bool wake(Ticket t) {
        auto guards=lock_ticket(t);
        if(!guards)return false;
        auto& s=slots[t.actor];
        if(!exact(s,t)||s.cancelled||s.notified||(s.phase!=armed&&s.phase!=parked))return false;
        s.notified=true;
        if(s.phase==parked){mark_pending(s,t.actor);publish(s,t.actor);}
        return true;
    }
    // Trusted carrier must have physically relinquished execution before calling.
    bool retire_to_wait(Ticket t,unsigned lane) {
        if(lane>=cursors.size())return false;
        std::lock_guard admission_guard(admissions[lane]);
        if(t.actor>=slots.size())return false;
        auto& s=slots[t.actor];std::lock_guard guard(s.lock);
        if(!exact(s,t)||s.phase!=armed||s.lane!=lane||!q.finish(t,lane))return false;
        if(s.cancelled){s.phase=idle;s.notified=false;return true;}
        if(s.notified){mark_pending(s,t.actor);publish(s,t.actor);}
        else s.phase=parked;
        return true;
    }
    bool retry(Ticket t) {
        auto guards=lock_ticket(t);
        if(!guards)return false;
        auto& s=slots[t.actor];
        return exact(s,t)&&s.phase==pending&&publish(s,t.actor);
    }
    bool cancel(Ticket t) {
        auto guards=lock_ticket(t);
        if(!guards)return false;
        std::optional<unsigned> released;
        {
            auto& s=slots[t.actor];
            if(!exact(s,t)||s.phase==idle||s.cancelled)return false;
            if(s.phase==running||s.phase==armed){s.cancelled=true;s.notified=false;return true;}
            if(s.phase==ready){if(!q.cancel(t))return false;released=s.lane;}
            if(s.phase==pending)clear_pending(s,t.actor);
            s.phase=idle;s.notified=false;s.cancelled=true;
        }
        guards->slot_guard.unlock();
        if(released)capacity_released(*released);
        return true;
    }
    bool complete(Ticket t,unsigned lane) {
        if(lane>=cursors.size())return false;
        std::lock_guard admission_guard(admissions[lane]);
        if(t.actor>=slots.size())return false;
        auto& s=slots[t.actor];std::lock_guard guard(s.lock);
        if(!exact(s,t)||(s.phase!=running&&s.phase!=armed)||s.lane!=lane||!q.finish(t,lane))return false;
        s.phase=idle;s.notified=false;return true;
    }
    // Advisory slot snapshot, not a transaction over the entire adapter.
    std::optional<Ticket> ready_ticket(unsigned id) {
        if(id>=slots.size())return std::nullopt;
        auto& s=slots[id];std::lock_guard guard(s.lock);
        if(s.phase!=ready)return std::nullopt;
        return Ticket{id,s.gen};
    }
    // Debug snapshot: all lane gates exclude every adapter mutation.
    // Check index membership in addition to the underlying queue invariant.
    bool invariant(){
        std::array<std::unique_lock<std::mutex>,4> gates;
        for(unsigned i=0;i<gates.size();++i)gates[i]=std::unique_lock(admissions[i]);
        std::array<unsigned,4> expected{};
        for(unsigned id=0;id<slots.size();++id){
            auto& s=slots[id];std::lock_guard guard(s.lock);
            if(s.phase==pending){
                if(s.lane>=cursors.size()||!s.notified||s.cancelled||!s.gen)return false;
                expected[s.lane]|=bit(id);
            }
        }
        for(unsigned lane=0;lane<cursors.size();++lane)
            if(cursors[lane].mask!=expected[lane]||cursors[lane].next>=slots.size())return false;
        return q.invariant();
    }
};

#ifndef ATTO_WAKE_LANE_LIBRARY_ONLY
int main(){
    using T=WakeLanes::Ticket;
    WakeLanes q;
    auto t=*q.enqueue(0,0);assert(q.claim(t,0)&&q.arm(t));
    auto a=*q.enqueue(1,0),b=*q.enqueue(2,0);
    assert(q.wake(t)&&!q.wake(t)&&!q.ready_ticket(0));
    assert(q.retire_to_wait(t,0)&&!q.ready_ticket(0)&&!q.retry(t));
    assert(q.cancel(a)&&q.retry(t)&&!q.retry(t)&&!q.wake(t));
    auto n=*q.ready_ticket(0);assert(n.gen==t.gen+1&&!q.cancel(t));
    assert(!q.claim(n,0)&&q.transfer(n,0,1)&&q.claim(n,1)&&q.complete(n,1));
    assert(q.cancel(b)&&q.invariant());
    // Late wake, cancellation while blocked, and stale notification after reuse.
    t=*q.enqueue(0,0);assert(q.claim(t,0)&&q.arm(t)&&q.retire_to_wait(t,0));
    a=*q.enqueue(1,0);b=*q.enqueue(2,0);
    assert(q.wake(t)&&!q.retry(t)&&q.cancel(t)&&!q.retry(t));
    assert(q.cancel(a)&&q.cancel(b));n=*q.enqueue(0,0);
    assert(n.gen==t.gen+1&&!q.wake(t)&&q.cancel(n));
    constexpr unsigned rounds=2000;
    std::array<T,rounds> tickets{};
    std::barrier gate(3);
    std::thread notifier([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();assert(q.wake(tickets[i]));gate.arrive_and_wait();}});
    std::thread retire([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();assert(q.retire_to_wait(tickets[i],0));gate.arrive_and_wait();}});
    for(unsigned i=0;i<rounds;++i){auto v=*q.enqueue(0,0);tickets[i]=v;assert(q.claim(v,0)&&q.arm(v));gate.arrive_and_wait();gate.arrive_and_wait();auto r=q.ready_ticket(0);assert(r&&r->gen==v.gen+1&&!q.wake(v)&&q.claim(*r,0)&&q.complete(*r,0)&&q.invariant());}
    notifier.join();retire.join();
    std::barrier gate2(3);
    std::thread notify2([&]{for(unsigned i=0;i<rounds;++i){gate2.arrive_and_wait();q.wake(tickets[i]);gate2.arrive_and_wait();}});
    std::thread canceller([&]{for(unsigned i=0;i<rounds;++i){gate2.arrive_and_wait();assert(q.cancel(tickets[i]));gate2.arrive_and_wait();}});
    for(unsigned i=0;i<rounds;++i){auto v=*q.enqueue(0,0);tickets[i]=v;assert(q.claim(v,0)&&q.arm(v));gate2.arrive_and_wait();gate2.arrive_and_wait();assert(q.retire_to_wait(v,0)&&!q.ready_ticket(0)&&!q.retry(v)&&q.invariant());}
    notify2.join();canceller.join();
    std::cout<<"WAKE_LANE_BRIDGE_PASS wake_retire=2000 cancel_wake=2000\n";
}
#endif
