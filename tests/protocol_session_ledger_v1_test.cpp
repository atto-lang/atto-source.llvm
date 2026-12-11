#include "ProtocolSessionLedgerV1.hpp"
#include <atomic>
#include <iostream>
#include <thread>
#include <set>
#include <tuple>
#include <array>
using L = oreslang::runtime::ProtocolSessionLedgerV1;
struct Opened {}; struct Closed {};
static void check(bool p) { if (!p) throw std::runtime_error("ledger invariant"); }
static L make(std::uint64_t limit = 2) {
    return L("Unopened", "Closed", 2, limit, {{"Unopened","Open","Opened",typeid(Opened)}, {"Opened","Close","Closed",typeid(Closed)}});
}
enum Op { open, close, admit, commit, reply, wrong, cancel, complete, abort_owned, restart };
using Event = std::pair<int,Op>;
using State = std::array<int,3>;
static std::pair<State,bool> oracle(State s, Event e) {
    if (e.second == restart) { bool ok = s[2] == 0; return {{9,9,std::min(2,s[2]+1)},ok}; }
    int old = s[e.first], n = old;
    switch (e.second) {
        case open: if(old==0)n=1; break;
        case close: if(old==4)n=5; break;
        case admit: if(old==1||old==5)++n; break;
        case commit: if(old==2||old==6)++n; break;
        case reply: if(old==3||old==7)++n; break;
        case wrong: break;
        case cancel: if((old>=1&&old<=3)||(old>=5&&old<=7))n=9; break;
        case complete: if(old==8)n=9; break;
        case abort_owned: if(old==0||old==4||old==8)n=9; break;
        case restart: throw std::logic_error("unreachable");
    }
    s[e.first]=n; return {s,n!=old};
}
struct Replay {
    L l=make(); std::array<L::H,2> h{l.open(),l.open()}; std::array<L::P,2> p{}; std::array<bool,2> closing{};
    bool apply(Event e, const State& before) {
        auto i=e.first;
        switch(e.second) {
            case open: case close: {auto x=l.prepare(h[i],e.second==open?"Open":"Close"); if(!x)return false; p[i]=x; closing[i]=e.second==close; return true;}
            case admit: return l.admit(p[i]);
            case commit: return l.commit(p[i]);
            case reply: {auto x=l.reply(p[i],closing[i]?typeid(Closed):typeid(Opened)); if(!x)return false; check(x->state()==(closing[i]?"Closed":"Opened")); h[i]=x; return true;}
            case wrong: return bool(l.reply(p[i],closing[i]?typeid(Opened):typeid(Closed)));
            case cancel: {
                const int old=before[i];
                const auto expected=(old==1||old==5)?L::Cancellation::not_admitted:
                    (old==2||old==6)?L::Cancellation::outcome_unknown:
                    (old==3||old==7)?L::Cancellation::committed:L::Cancellation::rejected;
                const auto actual=l.cancel_outcome(p[i]);
                check(actual==expected); return actual!=L::Cancellation::rejected;
            }
            case complete: return l.complete(h[i]);
            case abort_owned: return l.abort(h[i]);
            case restart: return l.restart();
        }
        throw std::logic_error("unknown op");
    }
};
int main() {
    std::vector<Event> events; for(int i=0;i<2;++i) for(int op=0;op<restart;++op)events.emplace_back(i,static_cast<Op>(op)); events.emplace_back(0,restart);
    State initial{0,0,0}; std::set<State> seen{initial}; std::vector<std::pair<State,std::vector<Event>>> queue{{initial,{}}};
    int attempts=0, accepted=0;
    for(std::size_t k=0;k<queue.size();++k){ auto work=queue[k]; for(auto e:events){Replay r; auto s=initial; for(auto prev:work.second){auto o=oracle(s,prev);check(r.apply(prev,s)==o.second);s=o.first;} check(s==work.first);auto o=oracle(s,e);check(r.apply(e,s)==o.second);++attempts;accepted+=o.second; if(seen.insert(o.first).second){auto trace=work.second;trace.push_back(e);queue.emplace_back(o.first,std::move(trace));}}}
    check(seen.size()==102 && attempts==1938 && accepted==460);
    auto l=make(4); auto other=make(4); auto h=l.open(); auto p=l.prepare(h,"Open"); check(!other.admit(p));check(l.cancel_outcome(p)==L::Cancellation::not_admitted);check(!l.cancel(p));
    h=l.open();p=l.prepare(h,"Open");check(l.admit(p));check(l.cancel_outcome(p)==L::Cancellation::outcome_unknown);
    h=l.open();p=l.prepare(h,"Open");check(l.admit(p)&&l.commit(p));check(l.cancel_outcome(p)==L::Cancellation::committed);check(!l.reply(p,typeid(Opened)));
    h=l.open();check(l.abort(h)&&!l.abort(h)&&!l.open());check(l.restart());check(!l.prepare(h,"Open"));
    for(int i=0;i<200;++i){auto r=make();auto t=r.prepare(r.open(),"Open");check(r.admit(t)&&r.commit(t));std::atomic<int> wins{0};std::atomic<bool> go{false};std::thread a([&]{while(!go.load())std::this_thread::yield();if(r.reply(t,typeid(Opened)))++wins;});std::thread b([&]{while(!go.load())std::this_thread::yield();if(r.cancel(t))++wins;});go=true;a.join();b.join();check(wins==1&&!r.reply(t,typeid(Opened)));}
    std::cout<<"PASS native ledger states="<<seen.size()<<" edges="<<attempts<<" accepted="<<accepted<<" races=200 HOST_ONLY\n";
}
