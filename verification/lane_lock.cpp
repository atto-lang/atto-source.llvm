// Host reference: actor lock first, then lane locks in ascending order.
#include "migration_budget.hpp"
#include "../src/main/cpp/oreslang/runtime/CarrierProbePolicy.hpp"
#include <array>
#include <barrier>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <thread>

template<unsigned A> class BasicWakeLanes;

template<unsigned A> class BasicQueues {
    friend class BasicWakeLanes<A>;
    static_assert(A>0 && A<=4096);
public:
    struct Ticket { unsigned actor; uint64_t gen; bool operator==(const Ticket&) const = default; };
private:
    enum Phase { idle, ready, running };
    struct Actor { std::mutex lock; uint64_t gen=0; Phase phase=idle; unsigned lane=0; MigrationBudget migration; };
    // Experimental host layout, not a portable claim about hardware cache size.
#ifndef ATTO_HOST_LANE_ALIGNMENT
#define ATTO_HOST_LANE_ALIGNMENT 64
#endif
    static_assert(ATTO_HOST_LANE_ALIGNMENT==64 || ATTO_HOST_LANE_ALIGNMENT==128);
    struct alignas(ATTO_HOST_LANE_ALIGNMENT) Lane {
        std::mutex lock; std::array<Ticket,2> entries{}; unsigned size=0;
    };
    static_assert(alignof(Lane)>=ATTO_HOST_LANE_ALIGNMENT);
    static_assert(sizeof(Lane)%ATTO_HOST_LANE_ALIGNMENT==0);
    std::array<Actor,A> actors{};
    std::array<Lane,4> lanes{};
    static unsigned domain(unsigned lane) { return lane/2; }
    static bool live(const Actor& a, Ticket t, Phase p, unsigned lane) {
        return t.gen!=0 && a.gen==t.gen && a.phase==p && a.lane==lane;
    }
    static void erase(Lane& q,unsigned pos) {
        for(unsigned i=pos+1;i<q.size;++i) q.entries[i-1]=q.entries[i];
        --q.size;
    }
public:
    uint64_t enqueue(unsigned id,unsigned lane) {
        if(id>=actors.size()||lane>=lanes.size()) return 0;
        auto& a=actors[id]; auto& q=lanes[lane];
        std::lock_guard actor_guard(a.lock); std::lock_guard lane_guard(q.lock);
        if(a.phase!=idle||a.gen==UINT64_MAX||q.size==q.entries.size()) return 0;
        ++a.gen; if(!a.migration.reset(a.gen)) std::terminate(); a.phase=ready; a.lane=lane; q.entries[q.size++]={id,a.gen}; return a.gen;
    }
    bool transfer(Ticket t,unsigned from,unsigned to) {
        if(t.actor>=actors.size()||from>=lanes.size()||to>=lanes.size()||from==to||domain(from)!=domain(to)) return false;
        auto& a=actors[t.actor]; std::lock_guard actor_guard(a.lock);
        if(!live(a,t,ready,from)||!a.migration.permits(t.gen)) return false;
        std::lock_guard low(lanes[from<to?from:to].lock);
        std::lock_guard high(lanes[from<to?to:from].lock);
        auto& src=lanes[from]; auto& dst=lanes[to];
        if(!src.size||src.entries[src.size-1]!=t||dst.size==dst.entries.size()) return false;
        if(!a.migration.consume(t.gen)) std::terminate();
        --src.size; dst.entries[dst.size++]=t; a.lane=to; return true;
    }
    // Snapshot under the lane lock, then release it before acquiring the
    // actor lock inside transfer. A snapshot never grants authority.
    std::optional<Ticket> peek_tail(unsigned lane) {
        if (lane>=lanes.size()) return std::nullopt;
        auto& q=lanes[lane]; std::lock_guard guard(q.lock);
        if(!q.size) return std::nullopt;
        return q.entries[q.size-1];
    }
    // Cursor is owned by the calling carrier, not shared. Topology ranks
    // candidates only; transfer revalidates domain, ticket, tail and budget.
    std::optional<Ticket> steal_for(oreslang::numa::ProbeCursor& cursor,
                                    const oreslang::numa::Plan& plan,
                                    unsigned to,bool soft,std::size_t budget) {
        const auto batch=cursor.next(plan,to,lanes.size(),soft,budget);
        for(std::size_t i=0;i<batch.count;++i) {
            const auto from=static_cast<unsigned>(batch.lanes[i]);
            if(domain(from)!=domain(to)) continue;
            auto t=peek_tail(from);
            if(t&&transfer(*t,from,to)) return t;
        }
        return std::nullopt;
    }
    bool claim(Ticket t,unsigned lane) {
        if(t.actor>=actors.size()||lane>=lanes.size()) return false;
        auto& a=actors[t.actor]; std::lock_guard actor_guard(a.lock);
        if(!live(a,t,ready,lane)) return false;
        auto& q=lanes[lane]; std::lock_guard lane_guard(q.lock);
        if(!q.size||q.entries[0]!=t) return false;
        erase(q,0); a.phase=running; return true;
    }
    bool cancel(Ticket t) {
        if(t.actor>=actors.size()) return false;
        auto& a=actors[t.actor]; std::lock_guard actor_guard(a.lock);
        if(!live(a,t,ready,a.lane)) return false;
        auto& q=lanes[a.lane]; std::lock_guard lane_guard(q.lock);
        for(unsigned i=0;i<q.size;++i) if(q.entries[i]==t) { erase(q,i); a.phase=idle; return true; }
        return false;
    }
    bool finish(Ticket t,unsigned lane) {
        if(t.actor>=actors.size()||lane>=lanes.size()) return false;
        auto& a=actors[t.actor]; std::lock_guard actor_guard(a.lock);
        if(!live(a,t,running,lane)) return false;
        a.phase=idle; return true;
    }
    // Debug snapshot only: lock every actor, then every lane, in index order.
    bool invariant() {
        std::array<std::unique_lock<std::mutex>,A> al;
        std::array<std::unique_lock<std::mutex>,4> ll;
        for(unsigned i=0;i<actors.size();++i) al[i]=std::unique_lock(actors[i].lock);
        for(unsigned i=0;i<lanes.size();++i) ll[i]=std::unique_lock(lanes[i].lock);
        return invariant_quiescent();
    }
private:
    // Caller must exclude ALL queue mutations. Private friend use only:
    // the wake adapter holds every admission gate, and owns this queue.
    bool invariant_quiescent() const {
        std::array<unsigned,A> seen{};
        for(unsigned l=0;l<lanes.size();++l) {
            const auto& q=lanes[l]; if(q.size>q.entries.size()) return false;
            for(unsigned i=0;i<q.size;++i) { auto t=q.entries[i]; if(t.actor>=actors.size()||!live(actors[t.actor],t,ready,l)||++seen[t.actor]!=1) return false; }
        }
        for(unsigned i=0;i<actors.size();++i) {
            const auto& a=actors[i];
            if(seen[i]!=(a.phase==ready?1u:0u)||a.lane>=lanes.size()||
               (a.phase!=idle&&!a.gen)||a.migration.used()>MigrationBudget::limit)return false;
        }
        return true;
    }
};
using Queues=BasicQueues<8>;
#ifndef ATTO_LANE_QUEUE_LIBRARY_ONLY
int main() {
    using T=Queues::Ticket;
    using namespace oreslang::numa;
    const auto plan=Plan::build({{0,0,0,0,0,0},{1,1,0,0,0,1},
                                 {2,0,0,0,0,0},{3,0,1,1,0,0}});
    assert(plan);
    Queues probe;
    ProbeCursor c0,c1;
    assert(probe.enqueue(0,1)==1&&probe.enqueue(1,2)==1);
    assert(!probe.steal_for(c0,*plan,0,false,63));
    assert(!probe.steal_for(c0,*plan,0,true,0));
    // Lane 2 is physically closest but outside the scheduler domain.
    assert((probe.steal_for(c0,*plan,0,true,63)==T{0,1}));
    assert((probe.steal_for(c1,*plan,1,true,63)==T{0,1}));
    assert(!probe.steal_for(c0,*plan,0,true,63)); // budget exhausted
    assert(probe.claim(T{0,1},1)&&probe.finish(T{0,1},1));
    assert(probe.claim(T{1,1},2)&&probe.finish(T{1,1},2));
    assert(probe.invariant());
    Queues bounded;
    assert(bounded.enqueue(0,0)==1);
    assert(bounded.transfer(T{0,1},0,1)&&bounded.transfer(T{0,1},1,0));
    assert(!bounded.transfer(T{0,1},0,1)&&bounded.claim(T{0,1},0)&&bounded.finish(T{0,1},0));
    assert(bounded.enqueue(0,1)==2&&!bounded.transfer(T{0,1},1,0)&&bounded.transfer(T{0,2},1,0));
    assert(bounded.invariant());
    constexpr unsigned rounds=2000;
    std::array<Queues,rounds> slots;
    std::array<bool,rounds> left{},right{};
    std::barrier gate(3);
    std::thread a([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();left[i]=slots[i].transfer(T{0,1},0,1);gate.arrive_and_wait();}});
    std::thread b([&]{for(unsigned i=0;i<rounds;++i){gate.arrive_and_wait();right[i]=slots[i].transfer(T{1,1},1,0);gate.arrive_and_wait();}});
    for(unsigned i=0;i<rounds;++i){auto& q=slots[i];assert(q.enqueue(0,0)==1&&q.enqueue(1,1)==1);gate.arrive_and_wait();gate.arrive_and_wait();assert(left[i]!=right[i]&&q.invariant());assert(q.cancel(T{0,1})&&q.cancel(T{1,1})&&q.invariant());}
    a.join();b.join();
    std::array<Queues,rounds> races;
    std::barrier gate2(3);
    std::thread mover([&]{for(auto& q:races){gate2.arrive_and_wait();q.transfer(T{0,1},0,1);gate2.arrive_and_wait();}});
    std::thread killer([&]{for(auto& q:races){gate2.arrive_and_wait();assert(q.cancel(T{0,1}));gate2.arrive_and_wait();}});
    for(auto& q:races){assert(q.enqueue(0,0)==1);gate2.arrive_and_wait();assert(q.invariant());gate2.arrive_and_wait();assert(q.invariant()&&!q.claim(T{0,1},0)&&!q.claim(T{0,1},1));assert(q.enqueue(0,1)==2&&!q.cancel(T{0,1})&&q.claim(T{0,2},1)&&q.finish(T{0,2},1));}
    mover.join();killer.join();
    std::cout<<"LANE_LOCK_PASS opposite=2000 cancel=2000\n";
}
#endif
