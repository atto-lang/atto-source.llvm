// Observed histories, 3/4 workers, two operations per worker. Not an unbounded proof.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <array>
#include <atomic>
#include <barrier>
#include <bit>
#include <cstdlib>
#include <iostream>
#include <thread>
using F=oreslang::runtime::NativeSelectContinuationFence<2>;
enum K { Claim, Cancel, Retain, Release, Advance, Stop, Ready };
struct Op { K k; unsigned slot=0,gen=1; };
struct State { unsigned p=0,e=0,g=1; bool closed=false; bool operator==(const State&) const=default; };
struct Event { Op op; unsigned begin=0,end=0; bool ok=false; };
static void need(bool ok) {if(!ok) std::abort();}
static bool step(State& s,Op o,unsigned lane) {
    unsigned bit=1u<<o.slot,own=1u<<lane;
    bool current=o.gen==s.g,room=std::popcount(s.p)+std::popcount(s.e)<2;
    switch(o.k) {
    case Claim: if(!s.closed&&current&&(s.p&bit)){s.p&=~bit;s.e|=own;return true;}break;
    case Cancel: if(s.p&bit){s.p&=~bit;return true;}break;
    case Retain: if(!s.closed&&current&&room){s.e|=own;return true;}break;
    case Release: if(s.e&own){s.e&=~own;return true;}break;
    case Advance: if(!s.closed&&current&&!s.e){++s.g;s.p=0;return true;}break;
    case Stop: if(!s.closed){s.closed=true;s.p=0;return true;}break;
    case Ready: return s.closed&&!s.p&&!s.e;
    }
    return false;
}
using History=std::array<Event,8>;
static bool linear(State s,const History& h,const State& end,unsigned count,unsigned mask=0) {
    if(mask==((1u<<count)-1))return s==end;
    for(unsigned i=0;i<count;++i){
        if(mask&(1u<<i))continue;
        bool blocked=false;
        for(unsigned j=0;j<count;++j)if(j!=i&&!(mask&(1u<<j))&&h[j].end<h[i].begin)blocked=true;
        if(blocked)continue;
        State n=s;
        if(step(n,h[i].op,i/2)==h[i].ok&&linear(n,h,end,count,mask|(1u<<i)))return true;
    }
    return false;
}
struct Scenario {unsigned p,e;std::array<Op,8> ops;};
static constexpr std::array<Scenario,5> cases{{
    {0,0,{{{Retain},{Release},{Retain},{Release},{Retain},{Release},{Retain},{Release}}}},
    {1,0,{{{Claim},{Release},{Cancel},{Stop},{Retain},{Release},{Ready},{Ready}}}},
    {0,1,{{{Release},{Ready},{Advance},{Retain,0,2},{Retain},{Release},{Stop},{Ready}}}},
    {3,0,{{{Claim,0},{Release},{Claim,1},{Release},{Cancel,0},{Cancel,1},{Stop},{Ready}}}},
    {0,3,{{{Release},{Release},{Release},{Release},{Stop},{Ready},{Retain},{Release}}}}
}};
int main(){
    unsigned histories=0;
    for(unsigned workers:{3u,4u})for(const auto& c:cases)for(unsigned trial=0;trial<128;++trial){
        F f;std::array<F::Ticket,2> tickets;std::array<F::Execution,4> leases;
        for(unsigned i=0;i<2;++i)if(c.p&(1u<<i))tickets[i]=f.register_continuation(1);
        for(unsigned i=0;i<workers;++i)if(c.e&(1u<<i)){leases[i]=f.try_retain_external(1);need(leases[i].valid());}
        History h{};std::atomic<unsigned> clock{0};std::barrier gate(static_cast<std::ptrdiff_t>(workers));
        auto worker=[&](unsigned lane){
            gate.arrive_and_wait();
            for(unsigned j=0;j<2;++j){
                unsigned i=lane*2+j;auto o=c.ops[i];auto& v=h[i];v.op=o;
                if((trial>>((i+trial)%7))&1u)std::this_thread::yield();
                v.begin=clock.fetch_add(1);
                switch(o.k){
                case Claim: leases[lane]=f.try_claim(tickets[o.slot]);v.ok=leases[lane].valid();break;
                case Cancel:v.ok=tickets[o.slot].close();break;
                case Retain:leases[lane]=f.try_retain_external(o.gen);v.ok=leases[lane].valid();break;
                case Release:v.ok=leases[lane].close();break;
                case Advance:v.ok=f.advance(o.gen);break;
                case Stop:v.ok=f.close();break;
                case Ready:v.ok=f.retirement_ready();break;
                }
                v.end=clock.fetch_add(1);
            }
        };
        std::array<std::thread,4> threads;
        for(unsigned i=0;i<workers;++i)threads[i]=std::thread(worker,i);
        for(unsigned i=0;i<workers;++i)threads[i].join();
        State end{0,0,static_cast<unsigned>(f.generation()),f.closed()};
        for(unsigned i=0;i<2;++i)if(tickets[i].active())end.p|=1u<<i;
        for(unsigned i=0;i<workers;++i)if(leases[i].valid())end.e|=1u<<i;
        need(f.pending_tickets()==static_cast<unsigned>(std::popcount(end.p)));
        need(f.executing()==static_cast<unsigned>(std::popcount(end.e)));
        need(f.retirement_ready()==(end.closed&&!end.p&&!end.e));
        need(linear(State{c.p,c.e,1,false},h,end,workers*2));++histories;
    }
    // All three retained before any release: capacity two forbids this history.
    History bad{{{{Retain},0,1,true},{{Release},6,7,true},{{Retain},2,3,true},{{Release},8,9,true},{{Retain},4,5,true},{{Release},10,11,true}}};
    need(!linear(State{},bad,State{},6));
    // A completed STOP must reject a subsequent retain, even with free capacity.
    History stopped{{{{Stop},0,1,true},{{Ready},2,3,true},{{Retain},4,5,true},{{Release},6,7,true},{{Ready},8,9,true},{{Ready},10,11,true}}};
    need(!linear(State{},stopped,State{0,0,1,true},6));
    std::cout<<"MANY_WORKER_HISTORY_PASS histories="<<histories<<" negative=2\n";
}
