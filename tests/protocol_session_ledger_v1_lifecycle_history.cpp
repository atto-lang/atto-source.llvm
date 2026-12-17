#if __has_include("ProtocolSessionLedgerV1.hpp")
#include "ProtocolSessionLedgerV1.hpp"
using L=oreslang::runtime::ProtocolSessionLedgerV1;
#else
#include "runtime/protocol_session_ledger_v1.hpp"
using L=oresforge::runtime::ProtocolSessionLedgerV1;
#endif
#include <array>
#include <atomic>
#include <iostream>
#include <thread>
#include <vector>

// Fixed two-session authority; observed histories, not exhaustive native schedules.
namespace {
enum Op { admit, commit, reply, wrong, cancel, complete, restart };
enum Out { no, yes, end, invalid_reply, not_admitted, unknown, committed, rejected };
struct Event { Op op; unsigned site, start, finish; Out out; };
using State=std::array<unsigned,2>; // 1 prepared, 2 admitted, 3 committed, 4 terminal, 5 removed
void check(bool ok) { if(!ok) throw std::runtime_error("lifecycle history invariant"); }
Out step(State& s, const Event& e) {
    if(e.op==restart) { s={5,5}; return yes; }
    auto& p=s[e.site];
    switch(e.op) {
    case admit: if(p==1) {p=2;return yes;} break;
    case commit: if(p==2) {p=3;return yes;} break;
    case reply: if(p==3) {p=4;return end;} break;
    case wrong: break;
    case cancel: {
        const auto result=p==1?not_admitted:p==2?unknown:p==3?committed:rejected;
        if(result!=rejected) p=5;
        return result;
    }
    case complete: if(p==4) {p=5;return yes;} break;
    case restart: break;
    }
    return no;
}
bool search(const std::vector<Event>& h, State s, unsigned used=0) {
    if(used==(1u<<h.size())-1) return true;
    for(unsigned i=0;i<h.size();++i) {
        if(used&(1u<<i)) continue;
        bool ready=true;
        for(unsigned j=0;j<h.size();++j)
            if(!(used&(1u<<j)) && h[j].finish<h[i].start) ready=false;
        if(!ready) continue;
        auto next=s;
        if(step(next,h[i])==h[i].out && search(h,next,used|(1u<<i))) return true;
    }
    return false;
}
void controls() {
    check(!search({{commit,0,0,1,yes}}, {1,1}));
    check(!search({{reply,0,0,1,end},{reply,0,2,3,end}}, {3,3}));
    check(!search({{cancel,0,0,1,not_admitted}}, {3,3}));
    check(!search({{wrong,0,0,1,end}}, {3,3}));
    check(!search({{cancel,0,0,1,committed},{commit,1,2,3,no}}, {3,2}));
    check(!search({{restart,0,0,1,yes},{reply,1,2,3,end}}, {3,3}));
    check(search({{commit,0,0,3,yes},{cancel,0,1,2,committed}}, {2,1}));
    check(search({{commit,0,0,3,no},{cancel,0,1,2,unknown}}, {2,1}));
}
void sample(State initial, std::array<unsigned,3> choices) {
    L l("Start","End",2,8,{{"Start","go","End",typeid(int)}});
    std::array<L::P,2> p;
    for(unsigned i=0;i<2;++i) {
        p[i]=l.prepare(l.open(),"go"); check(bool(p[i]));
        if(initial[i]>=2) check(l.admit(p[i]));
        if(initial[i]>=3) check(l.commit(p[i]));
    }
    std::atomic<unsigned> clock{0}, ready{0};
    std::array<L::H,3> returned{}; std::array<Event,3> events{};
    std::array<L::H,2> terminal{};
    auto call=[&](Op op,unsigned site,L::H& result) {
        const auto start=clock++; Out out=no;
        switch(op) {
        case admit: out=l.admit(p[site])?yes:no; break;
        case commit: out=l.commit(p[site])?yes:no; break;
        case reply: case wrong:
            result=l.reply(p[site],op==reply?typeid(int):typeid(bool));
            out=!result?no:result->state()=="End"?end:invalid_reply; break;
        case cancel:
            switch(l.cancel_outcome(p[site])) {
            case L::Cancellation::rejected: out=rejected; break;
            case L::Cancellation::not_admitted: out=not_admitted; break;
            case L::Cancellation::outcome_unknown: out=unknown; break;
            case L::Cancellation::committed: out=committed; break;
            } break;
        case complete: out=l.complete(terminal[site])?yes:no; break;
        case restart: out=l.restart()?yes:no; break;
        }
        return Event{op,site,start,clock++,out};
    };
    auto worker=[&](unsigned i) {
        ++ready; while(ready.load()!=3) std::this_thread::yield();
        auto x=choices[i]; events[i]=call(x==10?restart:static_cast<Op>(x%5),x==10?0:x/5,returned[i]);
    };
    std::thread a(worker,0),b(worker,1),c(worker,2); a.join();b.join();c.join();
    std::vector<Event> h(events.begin(),events.end());
    for(unsigned i=0;i<3;++i) if(returned[i]) {
        check(!terminal[events[i].site]); terminal[events[i].site]=returned[i];
    }
    // Sequential residual probes preserve the returned authority; no in-race handle publication.
    for(unsigned i=0;i<2;++i) {
        for(auto op:{admit,commit,wrong,reply,cancel,complete,complete}) {
            L::H result; h.push_back(call(op,i,result));
            if(result) {check(!terminal[i]); terminal[i]=result;}
        }
    }
    if(!search(h,initial)) {
        for(auto e:h) std::cerr<<e.op<<' '<<e.site<<' '<<e.start<<' '<<e.finish<<' '<<e.out<<'\n';
        throw std::runtime_error("no legal lifecycle serialization");
    }
    auto first=l.open(), second=l.open(); check(first && second && !l.open());
    check(l.abort(first) && l.abort(second));
}
}
int main() {
    controls(); unsigned cases=0;
    for(unsigned a=1;a<=3;++a) for(unsigned b=1;b<=3;++b)
        for(unsigned x=0;x<11;++x) for(unsigned y=0;y<11;++y) for(unsigned z=0;z<11;++z) {
            sample({a,b},{x,y,z}); ++cases;
        }
    check(cases==11979);
    std::cout<<"PASS two-session histories=11979 negative=6 positive=2 HOST_ONLY\n";
}
