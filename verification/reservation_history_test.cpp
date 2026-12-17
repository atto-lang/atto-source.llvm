#include "PhysicalReservationLedgerV1.hpp"
#include <array>
#include <atomic>
#include <barrier>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
using atto_reservation_v1::Ledger;
static void require(bool ok){if(!ok)throw std::runtime_error("reservation history mismatch");}
enum class Kind { reserve, reclaim, usage };
struct Event { Kind kind; unsigned id; unsigned charge,physical; unsigned start,end; bool ok; };
struct State { unsigned charge=0,physical=0; std::array<bool,4> live{}; unsigned count=0; };
static bool linearizable(const std::vector<Event>& events,unsigned cap,unsigned physicalCap){
    const auto all=(1u<<events.size())-1;
    const auto visit=[&](auto&& self,unsigned done,State s)->bool{
        if(done==all)return true;
        for(unsigned i=0;i<events.size();++i){
            if(done&(1u<<i))continue;
            const auto& e=events[i];bool ready=true;
            for(unsigned j=0;j<events.size();++j)if(!(done&(1u<<j))&&events[j].end<e.start)ready=false;
            if(!ready)continue;
            auto t=s;
            if(e.kind==Kind::reserve){
                const bool accepted=s.count<2&&e.charge<=cap-s.charge&&e.physical<=physicalCap-s.physical;
                if(accepted!=e.ok)continue;
                if(accepted){require(!t.live[e.id]);t.live[e.id]=true;++t.count;t.charge+=e.charge;t.physical+=e.physical;}
            }else if(e.kind==Kind::reclaim){
                if(s.live[e.id]!=e.ok)continue;
                if(e.ok){t.live[e.id]=false;--t.count;t.charge-=e.charge;t.physical-=e.physical;}
            }else if(s.charge!=e.charge||s.physical!=e.physical)continue;
            if(self(self,done|(1u<<i),t))return true;
        }
        return false;
    };
    return visit(visit,0,{});
}
int main(){
    unsigned histories=0,operations=0,overlaps=0;
    for(unsigned cap=1;cap<=4;++cap)for(unsigned physical=2;physical<=6;++physical)for(unsigned round=0;round<16;++round){
        Ledger<2> ledger(cap,physical);std::atomic<unsigned> clock{0};std::barrier start(2);
        std::array<std::vector<Event>,2> logs;
        auto worker=[&](unsigned w){
            auto& log=logs[w];log.reserve(7);start.arrive_and_wait();
            const unsigned c=1+(w+round)%2,p=c+1;
            const auto reserve=[&](unsigned id){Event e{Kind::reserve,id,c,p,++clock,0,false};auto r=ledger.reserve(c,p);e.ok=bool(r);e.end=++clock;log.push_back(e);return r;};
            const auto usage=[&]{Event e{Kind::usage,0,0,0,++clock,0,false};auto u=ledger.usage();e.charge=static_cast<unsigned>(u.charged);e.physical=static_cast<unsigned>(u.reserved);e.end=++clock;log.push_back(e);};
            const auto reclaim=[&](unsigned id,auto& r){if(!r)return;Event e{Kind::reclaim,id,c,p,++clock,0,false};e.ok=ledger.acknowledge_reclaim(*r);e.end=++clock;log.push_back(e);};
            auto a=reserve(2*w);usage();std::this_thread::yield();auto b=reserve(2*w+1);reclaim(2*w,a);reclaim(2*w+1,b);reclaim(2*w,a);usage();
        };
        std::thread a(worker,0),b(worker,1);a.join();b.join();auto u=ledger.usage();require(!u.charged&&!u.reserved);
        std::vector<Event> events=logs[0];events.insert(events.end(),logs[1].begin(),logs[1].end());require(linearizable(events,cap,physical));
        for(const auto& x:logs[0])for(const auto& y:logs[1])if(x.start<y.end&&y.start<x.end)++overlaps;
        operations+=static_cast<unsigned>(events.size());++histories;
    }
    // Mutation controls: impossible initial usage, impossible second admission,
    // and a stale reclaim reported successful after the first returned.
    require(!linearizable({{Kind::usage,0,1,1,1,2,false}},2,3));
    require(!linearizable({{Kind::reserve,0,2,3,1,2,true},{Kind::reserve,1,2,3,3,4,true}},2,3));
    require(!linearizable({{Kind::reserve,0,1,2,1,2,true},{Kind::reclaim,0,1,2,3,4,true},{Kind::reclaim,0,1,2,5,6,true}},2,3));
    require(histories==320);std::cout<<"RESERVATION_HISTORY_PASS histories="<<histories<<" operations="<<operations<<" overlaps="<<overlaps<<" mutants=3\n";
}
