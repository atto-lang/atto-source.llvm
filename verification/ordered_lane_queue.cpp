// Standalone host prototype: fixed ordered queues; trusted lane callers.
#include <array>
#include <barrier>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <thread>

class Queues {
public:
    struct Ticket { unsigned actor; uint64_t gen; bool operator==(const Ticket&) const = default; };
private:
    enum Phase { idle, ready, running };
    struct Actor { uint64_t gen=0; Phase phase=idle; unsigned lane=0; };
    struct Lane { std::array<Ticket,2> entries{}; unsigned size=0; };
    std::array<Actor,8> actors{};
    std::array<Lane,4> lanes{};
    std::mutex mutex;
    static unsigned domain(unsigned lane) { return lane/2; }
    bool live(Ticket t, Phase phase, unsigned lane) const {
        return t.actor<actors.size() && t.gen!=0 && actors[t.actor].gen==t.gen && actors[t.actor].phase==phase && actors[t.actor].lane==lane;
    }
    static void erase(Lane& q,unsigned pos) {
        for(unsigned i=pos+1;i<q.size;++i) q.entries[i-1]=q.entries[i];
        --q.size;
    }
public:
    uint64_t enqueue(unsigned actor,unsigned lane) {
        std::lock_guard guard(mutex);
        if(actor>=actors.size()||lane>=lanes.size()) return 0;
        auto& a=actors[actor]; auto& q=lanes[lane];
        if(a.phase!=idle||a.gen==UINT64_MAX||q.size==q.entries.size()) return 0;
        ++a.gen; a.phase=ready; a.lane=lane;
        q.entries[q.size++]={actor,a.gen}; return a.gen;
    }
    bool steal_tail(Ticket t,unsigned from,unsigned to) {
        std::lock_guard guard(mutex);
        if(from>=lanes.size()||to>=lanes.size()||from==to||domain(from)!=domain(to)||!live(t,ready,from)) return false;
        auto& src=lanes[from]; auto& dst=lanes[to];
        if(!src.size||src.entries[src.size-1]!=t||dst.size==dst.entries.size()) return false;
        --src.size; dst.entries[dst.size++]=t; actors[t.actor].lane=to; return true;
    }
    bool claim_head(Ticket t,unsigned lane) {
        std::lock_guard guard(mutex);
        if(lane>=lanes.size()||!live(t,ready,lane)) return false;
        auto& q=lanes[lane];
        if(!q.size||q.entries[0]!=t) return false;
        erase(q,0); actors[t.actor].phase=running; return true;
    }
    bool cancel(Ticket t) {
        std::lock_guard guard(mutex);
        if(t.actor>=actors.size()) return false;
        auto& a=actors[t.actor];
        if(!live(t,ready,a.lane)) return false;
        auto& q=lanes[a.lane];
        for(unsigned i=0;i<q.size;++i) if(q.entries[i]==t) { erase(q,i); a.phase=idle; return true; }
        return false;
    }
    bool finish(Ticket t,unsigned lane) {
        std::lock_guard guard(mutex);
        if(lane>=lanes.size()||!live(t,running,lane)) return false;
        actors[t.actor].phase=idle; return true;
    }
    bool invariant() {
        std::lock_guard guard(mutex);
        std::array<unsigned,8> seen{};
        for(unsigned l=0;l<lanes.size();++l) {
            const auto& q=lanes[l]; if(q.size>q.entries.size()) return false;
            for(unsigned i=0;i<q.size;++i) { auto t=q.entries[i]; if(!live(t,ready,l)||++seen[t.actor]!=1) return false; }
        }
        for(unsigned i=0;i<actors.size();++i) if(seen[i]!=(actors[i].phase==ready?1u:0u)) return false;
        return true;
    }
};
int main() {
    using T=Queues::Ticket;
    Queues q;
    assert(q.enqueue(0,0)==1&&q.enqueue(1,0)==1&&q.enqueue(2,1)==1);
    assert(!q.enqueue(3,0)&&!q.claim_head(T{1,1},0)&&!q.steal_tail(T{0,1},0,1));
    assert(!q.steal_tail(T{1,1},0,2)&&q.steal_tail(T{1,1},0,1));
    assert(!q.claim_head(T{1,1},1)&&q.claim_head(T{2,1},1)&&q.finish(T{2,1},1));
    assert(q.claim_head(T{1,1},1)&&!q.cancel(T{1,1})&&q.finish(T{1,1},1));
    assert(q.cancel(T{0,1})&&q.enqueue(0,0)==2&&!q.cancel(T{0,1})&&q.cancel(T{0,2}));
    assert(q.invariant());
    constexpr unsigned rounds=2000;
    std::array<Queues,rounds> slots;
    std::array<bool,rounds> stolen{},claimed{};
    std::barrier gate(3);
    std::thread thief([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();stolen[i]=slots[i].steal_tail(T{0,1},0,1);gate.arrive_and_wait();}});
    std::thread worker([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();claimed[i]=slots[i].claim_head(T{0,1},0);gate.arrive_and_wait();}});
    for(unsigned i=0;i<rounds;++i){auto& s=slots[i];assert(s.enqueue(0,0)==1);gate.arrive_and_wait();gate.arrive_and_wait();assert(stolen[i]!=claimed[i]);if(stolen[i])assert(s.claim_head(T{0,1},1));assert(s.finish(T{0,1},stolen[i]?1:0)&&s.invariant());}
    thief.join();worker.join();
    std::array<Queues,rounds> cancels;
    std::barrier gate2(3);
    std::thread mover([&]{for(auto& s:cancels){gate2.arrive_and_wait();s.steal_tail(T{0,1},0,1);gate2.arrive_and_wait();}});
    std::thread killer([&]{for(auto& s:cancels){gate2.arrive_and_wait();assert(s.cancel(T{0,1}));gate2.arrive_and_wait();}});
    for(auto& s:cancels){assert(s.enqueue(0,0)==1);gate2.arrive_and_wait();gate2.arrive_and_wait();assert(!s.claim_head(T{0,1},0)&&!s.claim_head(T{0,1},1)&&s.invariant());assert(s.enqueue(0,1)==2&&s.cancel(T{0,2}));}
    mover.join();killer.join();
    std::cout<<"ORDERED_LANE_PASS claim_races=2000 cancel_races=2000\n";
}
