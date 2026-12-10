// Bounded observed-history checker for the actual host queue prototype.
#define ATTO_LANE_QUEUE_LIBRARY_ONLY
#include "lane_lock.cpp"
#include <algorithm>
#include <atomic>
#include <chrono>

using Ticket = Queues::Ticket;
enum class Op { transfer, claim, cancel };
struct Call { Op op; unsigned lane; uint64_t gen; unsigned begin=0, end=0; bool ok=false; };
struct Model { unsigned lane=0, moves=0; bool ready=true; };

bool apply(Model& s, const Call& c, uint64_t generation, bool full) {
    if (!s.ready || c.gen!=generation) return false;
    switch(c.op) {
    case Op::transfer:
        if (c.lane!=s.lane || s.moves==2 || (full && s.lane==0)) return false;
        s.lane=1-s.lane; ++s.moves; return true;
    case Op::claim:
        if (c.lane!=s.lane) return false;
        s.ready=false; return true;
    case Op::cancel:
        s.ready=false; return true;
    }
    std::terminate();
}

bool linearizable(const std::array<Call,3>& calls, Model initial, uint64_t gen, bool full) {
    std::array<unsigned,3> order{0,1,2};
    do {
        bool valid=true;
        auto state=initial;
        for(unsigned i=0;i<3;++i) {
            const auto& c=calls[order[i]];
            for(unsigned j=i+1;j<3;++j)
                if(calls[order[j]].end<c.begin) valid=false;
            if(apply(state,c,gen,full)!=c.ok) valid=false;
        }
        if(valid)return true;
    } while(std::next_permutation(order.begin(),order.end()));
    return false;
}

int main() {
    // Negative controls: two successful claims, and a transfer that violates
    // a completed claim's real-time precedence.
    assert(!linearizable({{{Op::claim,0,1,1,4,true},{Op::claim,0,1,2,5,true},{Op::cancel,0,1,3,6,false}}}, {},1,false));
    assert(!linearizable({{{Op::claim,0,1,1,2,true},{Op::transfer,0,1,3,4,true},{Op::cancel,0,1,5,6,false}}}, {},1,false));
    constexpr unsigned rounds=6000;
    Queues q;
    std::array<Call,3> calls{};
    std::atomic<unsigned> clock{0};
    std::barrier gate(4);
    std::array<std::thread,3> workers;
    for(unsigned w=0;w<3;++w) workers[w]=std::thread([&,w]{
        for(unsigned i=0;i<rounds;++i){
            gate.arrive_and_wait();
            auto& c=calls[w]; const Ticket t{0,c.gen};
            c.begin=clock.fetch_add(1);
            switch(c.op){
            case Op::transfer: c.ok=q.transfer(t,c.lane,1-c.lane); break;
            case Op::claim: c.ok=q.claim(t,c.lane); break;
            case Op::cancel: c.ok=q.cancel(t); break;
            }
            c.end=clock.fetch_add(1);
            gate.arrive_and_wait();
        }
    });
    const auto start=std::chrono::steady_clock::now();
    for(unsigned i=0;i<rounds;++i){
        auto gen=q.enqueue(0,0); assert(gen==i+1);
        const bool full=i%4==0;
        const bool exhausted=i%4==1;
        const bool stale=i%4==2;
        uint64_t a=0,b=0;
        if(full){a=q.enqueue(1,1);b=q.enqueue(2,1);assert(a&&b);}
        if(exhausted){assert(q.transfer({0,gen},0,1));assert(q.transfer({0,gen},1,0));}
        calls={{{Op::transfer,0,stale?gen-1:gen},{Op::claim,i%3==0?1u:0u,gen},{Op::cancel,0,gen}}};
        clock.store(0);
        gate.arrive_and_wait();gate.arrive_and_wait();
        assert(linearizable(calls,{0,exhausted?2u:0u,true},gen,full));
        if(calls[1].ok)assert(q.finish({0,gen},calls[1].lane));
        else if(!calls[2].ok)assert(q.cancel({0,gen}));
        if(full){assert(q.cancel({1,a}));assert(q.cancel({2,b}));}
        assert(q.invariant());
    }
    for(auto& worker:workers)worker.join();
    const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count();
    std::cout<<"LANE_HISTORY_PASS histories=6000 calls=18000 controls=2 elapsed_ms="<<ms<<'\n';
}
