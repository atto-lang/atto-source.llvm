// Bounded concurrent history checker for the actual native continuation fence.
// Each worker owns its own Execution object; the fence outlives all workers.
// This is not a proof over arbitrary histories, scheduler integration or guest ABI.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <thread>

using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
enum class Op { claim0, claim1, cancel0, cancel1, close, advance, release, ready };
struct Event { Op op; unsigned begin=0, end=0; int result=-1; };
struct State {
    std::array<bool,2> pending{true,true};
    unsigned running=0, generation=1;
    bool closed=false, original_active=false;
    bool operator==(const State&) const = default;
};
void require(bool ok) { if (!ok) std::abort(); }
constexpr int no=0, yes=1, closed=2, stale=3, retained=4;
int reference(State& s, Op op) {
    switch(op) {
    case Op::claim0: case Op::claim1: {
        const unsigned i=op==Op::claim0?0:1;
        if (!s.pending[i]) return no;
        s.pending[i]=false; ++s.running; return yes;
    }
    case Op::cancel0: case Op::cancel1: {
        const unsigned i=op==Op::cancel0?0:1;
        if (!s.pending[i]) return no;
        s.pending[i]=false; return yes;
    }
    case Op::close:
        if (s.closed) return no;
        s.closed=true; s.pending={false,false}; return yes;
    case Op::advance:
        if (s.closed) return closed;
        if (s.generation!=1) return stale;
        if (s.running) return retained;
        ++s.generation; s.pending={false,false}; return yes;
    case Op::release:
        // Release names the original lease only, not any outstanding claim.
        if (!s.original_active) return no;
        s.original_active=false; --s.running; return yes;
    case Op::ready: return s.closed && !s.running && !s.pending[0] && !s.pending[1];
    }
    std::abort();
}
// All six serializations; reject any violating measured response-before-invocation.
bool linearizable(State initial, const std::array<Event,3>& events, const State& final) {
    std::array<unsigned,3> order{0,1,2};
    do {
        bool valid=true;
        for (unsigned i=0;i<3;++i) for (unsigned j=i+1;j<3;++j)
            if(events[order[j]].end<events[order[i]].begin) valid=false;
        if (!valid) continue;
        State s=initial;
        for (auto i:order) if(reference(s,events[i].op)!=events[i].result) { valid=false; break; }
        if(valid && s==final) return true;
    } while(std::next_permutation(order.begin(),order.end()));
    return false;
}
struct Scenario { bool preclaim; std::array<Op,3> ops; };
constexpr std::array scenarios{
    Scenario{false,{Op::claim0,Op::cancel0,Op::close}},
    Scenario{false,{Op::claim0,Op::claim0,Op::advance}},
    Scenario{false,{Op::claim0,Op::claim1,Op::close}},
    Scenario{false,{Op::claim0,Op::advance,Op::close}},
    Scenario{false,{Op::advance,Op::advance,Op::cancel1}},
    Scenario{false,{Op::cancel0,Op::cancel1,Op::advance}},
    Scenario{true,{Op::release,Op::close,Op::ready}},
    Scenario{true,{Op::release,Op::advance,Op::claim1}},
    Scenario{true,{Op::release,Op::advance,Op::close}},
    Scenario{true,{Op::close,Op::ready,Op::claim1}},
    Scenario{false,{Op::close,Op::close,Op::ready}},
    Scenario{true,{Op::release,Op::cancel1,Op::claim1}}
};
int advance(Fence& f) {
    switch(f.try_advance(1)) {
    case Fence::AdvanceStatus::advanced: return yes;
    case Fence::AdvanceStatus::closed: return closed;
    case Fence::AdvanceStatus::stale_generation: return stale;
    case Fence::AdvanceStatus::execution_retained: return retained;
    case Fence::AdvanceStatus::generation_exhausted: std::abort();
    }
    std::abort();
}
void emit_receipt(const Scenario& c, const std::array<Event,3>& events, const State& final) {
    const char* path=std::getenv("ATTO_COMPLETION_RECEIPTS");
    if(!path||!*path) return;
    const auto bit=[](bool b){return b?"true":"false";};
    constexpr std::array advance_status{"invalid","advanced","closed","stale_generation","execution_retained"};
    constexpr std::array names{"claim0","claim1","cancel0","cancel1","close","advance","release","ready"};
    std::ofstream out(path,std::ios::app);
    require(bool(out));
    out<<"{\"schema\":\"atto.completion.history.v2\",\"preclaim\":"<<bit(c.preclaim)<<",\"events\":[";
    for(unsigned i=0;i<3;++i){
        const auto& e=events[i];
        if(i)out<<',';
        out<<"{\"op\":\""<<names[static_cast<unsigned>(e.op)]<<"\",\"begin\":"<<e.begin
           <<",\"end\":"<<e.end<<",\"result\":"<<bit(e.result==yes);
        require(e.result>=no && e.result<=retained);
        if(e.op==Op::advance) require(e.result!=no);
        else require(e.result==no||e.result==yes);
        out<<",\"status\":\""<<(e.op==Op::advance?advance_status[static_cast<unsigned>(e.result)]:(e.result==yes?"yes":"no"))<<"\"}";
    }
    out<<"],\"final\":{\"pending\":["<<bit(final.pending[0])<<','<<bit(final.pending[1])
       <<"],\"running\":"<<final.running<<",\"generation\":"<<final.generation
       <<",\"closed\":"<<bit(final.closed)<<",\"original_active\":"<<bit(final.original_active)<<"}}\n";
    out.close(); require(bool(out));
}
unsigned check_history(const Scenario& c, unsigned round, const std::array<unsigned,3>* ordered=nullptr) {
    Fence f(1);
    const std::array tickets{f.register_continuation(1),f.register_continuation(1)};
    Fence::Execution original;
    State initial;
    if(c.preclaim) { original=f.try_claim(tickets[0]); require(original.valid()); initial.pending[0]=false; initial.running=1; initial.original_active=true; }
    std::array<Fence::Execution,3> claims;
    std::array<Event,3> events{};
    std::atomic<unsigned> clock{0};
    std::barrier start(3);
    auto invoke=[&](unsigned i){
        auto& e=events[i]; e.op=c.ops[i];
        for(unsigned j=0;j<(round+i*7)%11;++j) std::this_thread::yield();
        e.begin=clock.fetch_add(1);
        // Vary the overlap between invocation and response, independent of the lock.
        if ((round+i)%3==0) std::this_thread::yield();
        switch(e.op) {
        case Op::claim0: case Op::claim1:
            claims[i]=f.try_claim(tickets[e.op==Op::claim0?0:1]);
            e.result=claims[i].valid(); break;
        case Op::cancel0: case Op::cancel1: e.result=tickets[e.op==Op::cancel0?0:1].close(); break;
        case Op::close: e.result=f.close(); break;
        case Op::advance: e.result=advance(f); break;
        case Op::release: e.result=original.close(); break;
        case Op::ready: e.result=f.retirement_ready(); break;
        }
        e.end=clock.fetch_add(1);
    };
    if(ordered) {
        // Native Execution is move-only and not concurrently shareable.
        // Join before invoking the next operation on the same handle.
        for(auto i:*ordered) { std::thread worker([&,i]{invoke(i);}); worker.join(); }
    } else {
        std::array<std::thread,3> workers;
        for(unsigned i=0;i<3;++i) workers[i]=std::thread([&,i]{start.arrive_and_wait();invoke(i);});
        for(auto& worker:workers) worker.join();
    }
    State final{{tickets[0].active(),tickets[1].active()},static_cast<unsigned>(f.executing()),static_cast<unsigned>(f.generation()),f.closed(),original.valid()};
    require(f.pending_tickets()==unsigned(final.pending[0])+unsigned(final.pending[1]));
    require(final.running==unsigned(original.valid())+unsigned(claims[0].valid())+unsigned(claims[1].valid())+unsigned(claims[2].valid()));
    require(f.retirement_ready()==(final.closed&&!final.running&&!final.pending[0]&&!final.pending[1]));
    if(!linearizable(initial,events,final)) {
        for(const auto& e:events) std::cerr<<int(e.op)<<':'<<e.begin<<','<<e.end<<'='<<e.result<<'\n';
        std::abort();
    }
    emit_receipt(c,events,final);
    unsigned overlaps=0;
    for(unsigned i=0;i<3;++i) for(unsigned j=i+1;j<3;++j)
        if(events[i].begin<events[j].end && events[j].begin<events[i].end) ++overlaps;
    (void)f.close();
    (void)original.close(); for(auto& lease:claims) (void)lease.close();
    require(f.retirement_ready());
    return overlaps;
}
void mutation_controls() {
    State initial, final{{false,false},1,1,true};
    // Concurrent claim and cancel of the same ticket cannot both win.
    const std::array impossible{Event{Op::claim0,0,4,yes},Event{Op::cancel0,1,5,yes},Event{Op::close,2,3,yes}};
    require(!linearizable(initial,impossible,final));
    // This receipt is serializable if order is ignored, but close completed before claim began.
    const std::array order_violation{Event{Op::close,0,1,yes},Event{Op::claim0,2,3,yes},Event{Op::cancel1,4,5,no}};
    require(!linearizable(initial,order_violation,final));
    auto positive=order_violation; positive[0]={Op::close,2,3,yes};positive[1]={Op::claim0,0,1,yes};
    require(linearizable(initial,positive,final));
    // Logical close cannot retire the preclaimed execution before release.
    State held{{false,true},1,1,false,true}, done{{false,false},0,1,true};
    const std::array premature{Event{Op::close,0,1,yes},Event{Op::ready,2,3,yes},Event{Op::release,4,5,yes}};
    require(!linearizable(held,premature,done));
    State both{{false,false},2,1,false,true}, peer{{false,false},1,1,false,false};
    std::array duplicate{Event{Op::release,0,1,yes},Event{Op::release,2,3,no},Event{Op::ready,4,5,no}};
    require(linearizable(both,duplicate,peer));
    duplicate[1].result=yes;
    require(!linearizable(both,duplicate,State{{false,false},0,1,false,false}));
    const std::array absent{Event{Op::release,0,1,yes},Event{Op::ready,2,3,no},Event{Op::ready,4,5,no}};
    require(!linearizable(peer,absent,State{{false,false},0,1,false,false}));
}
int main(){
    mutation_controls();
    unsigned histories=0,overlaps=0;
    for(const auto& c:scenarios) for(unsigned round=0;round<256;++round) {
        overlaps+=check_history(c,round); ++histories;
    }
    require(histories==3072 && overlaps>0);
    std::cout<<"NATIVE_COMPLETION_LINEARIZABILITY_PASS histories="<<histories<<" operations="<<3*histories<<" overlapping_pairs="<<overlaps<<" mutation_controls=3 positive_controls=1\n";
    constexpr std::array identity{
        Scenario{true,{Op::claim1,Op::release,Op::release}},
        Scenario{false,{Op::claim0,Op::release,Op::close}},
        Scenario{true,{Op::release,Op::release,Op::advance}}
    };
    unsigned ordered_count=0;
    auto all_orders=[&](const Scenario& c){
        std::array<unsigned,3> order{0,1,2};
        do { require(check_history(c,0,&order)==0); ++ordered_count; }
        while(std::next_permutation(order.begin(),order.end()));
    };
    for(const auto& c:scenarios) all_orders(c);
    for(const auto& c:identity) all_orders(c);
    require(ordered_count==90);
    std::cout<<"NATIVE_RELEASE_IDENTITY_PASS ordered_histories=90 additional_operations=270 identity_negative_controls=2 identity_positive_controls=1\n";
}
