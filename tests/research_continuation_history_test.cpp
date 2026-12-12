// Bounded real-time linearizability check of native host fence, not scheduler proof.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <thread>

namespace {
using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
using A = Fence::AdmissionStatus;
using G = Fence::AdvanceStatus;
enum Op { claim, cancel, advance, seal, release, admit };
struct Model {
    bool pending=true, closed=false, retained=false, extra=false;
    unsigned generation=1, running=0;
    int step(Op op) {
        switch(op) {
        case claim: if(!pending||closed)return 0;pending=false;++running;return 1;
        case cancel: if(!pending)return 0;pending=false;return 1;
        case advance:
            if(closed)return 2;
            if(running)return 3;
            ++generation;pending=false;extra=false;return 1;
        case seal: if(closed)return 0;closed=true;pending=false;extra=false;return 1;
        case release: if(!retained)return 0;retained=false;--running;return 1;
        case admit:
            if(closed)return 2;
            if(generation!=1)return 3;
            if(unsigned(pending)+unsigned(extra)+running==2)return 4;
            extra=true;return 1;
        }
        std::abort();
    }
};
struct Event { unsigned begin=0,end=0; int result=0; };
struct Scenario { std::array<Op,3> ops; bool retained; };
constexpr std::array<Scenario,5> scenarios{{
    {{claim,cancel,advance},false}, {{claim,seal,admit},false},
    {{claim,release,advance},true}, {{cancel,release,admit},true},
    {{claim,claim,seal},false}
}};
constexpr unsigned rounds=2000;
void require(bool b){if(!b)std::abort();}
bool linearizable(const Scenario& s,const std::array<Event,3>& e,const Model& final) {
    std::array<unsigned,3> order{0,1,2};
    do {
        bool ok=true;
        for(unsigned i=0;i<3;++i)for(unsigned j=i+1;j<3;++j)
            if(e[order[j]].end<e[order[i]].begin)ok=false;
        Model m; m.retained=s.retained;m.running=unsigned(s.retained);
        for(auto k:order)if(m.step(s.ops[k])!=e[k].result)ok=false;
        if(ok&&m.pending==final.pending&&m.extra==final.extra&&m.closed==final.closed&&
           m.generation==final.generation&&m.running==final.running&&m.retained==final.retained)return true;
    }while(std::next_permutation(order.begin(),order.end()));
    return false;
}
struct Harness {
    std::optional<Fence> fence;
    Fence::Ticket target, extra;
    Fence::Execution retained;
    std::array<Fence::Execution,3> executions;
    std::array<Event,3> events;
    std::atomic<unsigned> clock{0};
    std::barrier<> start{4},done{4};
    Scenario scenario=scenarios[0];
    int invoke(unsigned k) {
        switch(scenario.ops[k]) {
        case claim: executions[k]=fence->try_claim(target);return executions[k].valid();
        case cancel:return target.close();
        case advance:{auto r=fence->try_advance(1);if(r==G::advanced)return 1;if(r==G::closed)return 2;if(r==G::execution_retained)return 3;std::abort();}
        case seal:return fence->close();
        case release:return retained.close();
        case admit:{auto r=fence->try_register_continuation(1);if(r.status==A::accepted){extra=std::move(r.ticket);return 1;}if(r.status==A::closed)return 2;if(r.status==A::stale_generation)return 3;if(r.status==A::capacity_exhausted)return 4;std::abort();}
        }
        std::abort();
    }
    void worker(unsigned k) {
        for(unsigned i=0;i<scenarios.size()*rounds;++i){
            start.arrive_and_wait();
            events[k].begin=clock.fetch_add(1);
            events[k].result=invoke(k);
            events[k].end=clock.fetch_add(1);
            done.arrive_and_wait();
        }
    }
    void run(){
        // A deliberately impossible double claim must fail the checker.
        std::array<Event,3> bad{{{0,3,1},{1,4,1},{2,5,1}}};
        Model impossible;impossible.pending=false;impossible.closed=true;impossible.running=2;
        require(!linearizable(scenarios[4],bad,impossible));
        // Real-time ordering excludes a claim that appears after a completed close.
        std::array<Event,3> late{{{2,3,1},{4,5,0},{0,1,1}}};
        Model lateFinal;lateFinal.pending=false;lateFinal.closed=true;lateFinal.running=1;
        require(!linearizable(scenarios[4],late,lateFinal));
        std::thread a([&]{worker(0);}),b([&]{worker(1);}),c([&]{worker(2);});
        unsigned histories=0;
        for(const auto& s:scenarios){scenario=s;for(unsigned i=0;i<rounds;++i){
            fence.emplace(1);target=fence->register_continuation(1);extra={};
            if(s.retained)retained=fence->try_claim(fence->register_continuation(1));
            require(retained.valid()==s.retained);clock.store(0);
            start.arrive_and_wait();done.arrive_and_wait();
            Model observed;observed.pending=target.active();observed.extra=extra.active();
            observed.closed=fence->closed();observed.generation=static_cast<unsigned>(fence->generation());
            observed.running=static_cast<unsigned>(fence->executing());observed.retained=retained.valid();
            require(fence->pending_tickets()==unsigned(observed.pending)+unsigned(observed.extra));
            require(linearizable(s,events,observed));++histories;
            for(auto& l:executions)if(l.valid())require(l.close());
            if(retained.valid())require(retained.close());
            if(!fence->closed())require(fence->close());
            require(fence->retirement_ready());target={};extra={};fence.reset();
        }}
        a.join();b.join();c.join();
        std::cout<<"HOST_HISTORY_PASS histories="<<histories<<" operations="<<3*histories<<" controls=2\n";
    }
};
}
int main(){Harness h;h.run();}
