// Actual fence histories; finite observed executions, not an unbounded proof.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <array>
#include <atomic>
#include <barrier>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <thread>
using F = oreslang::runtime::NativeSelectContinuationFence<2>;
enum K { Reg, Claim, Cancel, Retain, Release, Advance, Stop, Ready };
struct Op { K k; unsigned slot=0; unsigned gen=1; };
struct State { unsigned p=0,e=0,g=1; bool closed=false; bool operator==(const State&) const = default; };
struct Event { Op op; unsigned begin=0,end=0; bool ok=false; };
using History = std::array<Event,4>;
static void need(bool b) { if (!b) std::abort(); }
static bool step(State& s, Op o, unsigned lane) {
    unsigned bit=1u<<o.slot, own=1u<<lane;
    bool room=std::popcount(s.p)+std::popcount(s.e)<2;
    bool current=o.gen==s.g;
    switch(o.k) {
    case Reg: if (!s.closed && current && room) {s.p|=bit; return true;} break;
    case Claim: if (!s.closed && current && (s.p&bit)) {s.p&=~bit;s.e|=own;return true;} break;
    case Cancel: if (s.p&bit) {s.p&=~bit;return true;} break;
    case Retain: if (!s.closed && current && room) {s.e|=own;return true;} break;
    case Release: if (s.e&own) {s.e&=~own;return true;} break;
    case Advance: if (!s.closed && current && !s.e) {++s.g;s.p=0;return true;} break;
    case Stop: if (!s.closed) {s.closed=true;s.p=0;return true;} break;
    case Ready: return s.closed && !s.e && !s.p;
    }
    return false;
}
static bool linear(State s,const History& h,const State& final,unsigned mask=0) {
    if(mask==15) return s==final;
    for(unsigned i=0;i<4;++i) {
        if(mask&(1u<<i)) continue;
        bool blocked=false;
        for(unsigned j=0;j<4;++j) if(j!=i && !(mask&(1u<<j)) && h[j].end<h[i].begin) blocked=true;
        if(blocked) continue;
        State n=s;
        if(step(n,h[i].op,i/2)==h[i].ok && linear(n,h,final,mask|(1u<<i))) return true;
    }
    return false;
}
struct Scenario { unsigned p,e; std::array<Op,4> ops; };
static constexpr std::array<Scenario,6> cases{{
    {1,0,{{{Retain},{Release},{Retain},{Release}}}},
    {1,2,{{{Claim,0},{Release},{Release},{Ready}}}},
    {1,0,{{{Claim,0},{Release},{Cancel,0},{Stop}}}},
    {0,1,{{{Release},{Ready},{Advance},{Retain,0,2}}}},
    {0,0,{{{Reg,0},{Cancel,0},{Reg,1},{Stop}}}},
    {0,3,{{{Release},{Ready},{Stop},{Release}}}}
}};
int main() {
    unsigned histories=0;
    for(const auto& c:cases) for(unsigned trial=0;trial<256;++trial) {
        F f; std::array<F::Ticket,2> tickets; std::array<F::Execution,2> leases;
        for(unsigned i=0;i<2;++i) if(c.p&(1u<<i)) tickets[i]=f.register_continuation(1);
        for(unsigned i=0;i<2;++i) if(c.e&(1u<<i)) {leases[i]=f.try_retain_external(1);need(leases[i].valid());}
        History h{}; std::atomic<unsigned> clock{0}; std::barrier gate(2);
        auto worker=[&](unsigned lane) {
            gate.arrive_and_wait();
            for(unsigned j=0;j<2;++j) {
                unsigned i=lane*2+j; auto o=c.ops[i]; auto& v=h[i]; v.op=o;
                if((trial>>(lane*2+j))&1u) std::this_thread::yield();
                v.begin=clock.fetch_add(1);
                switch(o.k) {
                case Reg: {auto a=f.try_register_continuation(o.gen);v.ok=a.status==F::AdmissionStatus::accepted;tickets[o.slot]=a.ticket;break;}
                case Claim: leases[lane]=f.try_claim(tickets[o.slot]);v.ok=leases[lane].valid();break;
                case Cancel: v.ok=tickets[o.slot].close();break;
                case Retain: leases[lane]=f.try_retain_external(o.gen);v.ok=leases[lane].valid();break;
                case Release: v.ok=leases[lane].close();break;
                case Advance: v.ok=f.advance(o.gen);break;
                case Stop: v.ok=f.close();break;
                case Ready: v.ok=f.retirement_ready();break;
                }
                v.end=clock.fetch_add(1);
            }
        };
        std::thread a(worker,0),b(worker,1);a.join();b.join();
        State end{0,0,static_cast<unsigned>(f.generation()),f.closed()};
        for(unsigned i=0;i<2;++i) {if(tickets[i].active())end.p|=1u<<i;if(leases[i].valid())end.e|=1u<<i;}
        need(f.pending_tickets()==static_cast<unsigned>(std::popcount(end.p)));
        need(f.executing()==static_cast<unsigned>(std::popcount(end.e)));
        need(f.retirement_ready()==(end.closed&&!end.p&&!end.e));
        need(linear(State{c.p,c.e,1,false},h,end));++histories;
    }
    // Impossible simultaneous over-admission with one preexisting pending credit.
    History bad{{{{Retain},0,4,true},{{Release},5,6,true},{{Retain},1,2,true},{{Ready},3,7,false}}};
    // Both retains complete before the first release starts, so neither can be justified.
    need(!linear(State{1,0,1,false},bad,State{1,2,1,false}));
    std::cout<<"ACTUAL_CONTINUATION_HISTORY_PASS histories="<<histories<<" negative=1\n";
}
