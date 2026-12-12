#include <array>
#include <atomic>
#include <iostream>
#include <thread>
#include <vector>

// Bounded complete histories; one fresh logical ID per open invocation.
namespace history_test {
enum class Kind { open, abort, restart };
struct Event { Kind kind; unsigned id, start, end; bool ok; };
struct State { unsigned generation=1, issued=0, live=0; bool retired=false; };
static void check(bool ok) { if (!ok) throw std::runtime_error("history invariant"); }
static unsigned count(unsigned n) { unsigned result=0; for (;n;n>>=1) result+=n&1u; return result; }
static bool search(const std::vector<Event>& es, unsigned cap, unsigned limit, State s, unsigned done) {
    if (done == (1u<<es.size())-1) return true;
    for (unsigned i=0;i<es.size();++i) {
        if (done&(1u<<i)) continue;
        const auto& e=es[i]; bool ready=true;
        for (unsigned j=0;j<es.size();++j)
            if (!(done&(1u<<j)) && es[j].end<e.start) ready=false;
        if (!ready) continue;
        auto next=s; bool ok=false; const auto bit=1u<<e.id;
        switch (e.kind) {
        case Kind::open:
            ok=!s.retired && count(s.live)<cap && s.issued<limit;
            if (ok) { ++next.issued; next.live|=bit; } break;
        case Kind::abort:
            ok=bool(s.live&bit); if (ok) next.live&=~bit; break;
        case Kind::restart:
            ok=!s.retired && s.generation<limit;
            next.live=0;
            if (ok) { ++next.generation; next.issued=0; }
            else next.retired=true;
            break;
        }
        if (ok==e.ok && search(es,cap,limit,next,done|(1u<<i))) return true;
    }
    return false;
}
static bool accepts(const std::vector<Event>& es,unsigned cap,unsigned limit) {
    check(es.size()<=20); return search(es,cap,limit,State{},0);
}
static void controls() {
    using K=Kind;
    check(!accepts({{K::abort,1,0,1,true},{K::open,1,2,3,true}},1,2));
    check(!accepts({{K::open,1,0,2,true},{K::open,2,1,3,true}},1,2));
    check(!accepts({{K::open,1,0,1,true},{K::restart,0,2,3,true},{K::abort,1,4,5,true}},1,2));
    check(accepts({{K::open,1,0,1,true},{K::open,2,2,5,false},{K::abort,1,3,4,true}},1,2));
    check(accepts({{K::open,1,0,1,true},{K::open,2,2,5,true},{K::abort,1,3,4,true}},1,2));
}
static void sample(unsigned cap,unsigned limit,bool restart) {
    L l("Start","End",cap,limit,{});
    std::atomic<unsigned> clock{0}, ready{0};
    std::array<L::H,12> hs{}; std::array<Event,20> es{};
    auto open=[&](unsigned i,unsigned id) { auto start=clock++; hs[id]=l.open(); es[i]={Kind::open,id,start,clock++,bool(hs[id])}; };
    auto abort=[&](unsigned i,unsigned id) { auto start=clock++; bool ok=l.abort(hs[id]); es[i]={Kind::abort,id,start,clock++,ok}; };
    auto sync=[&] { ++ready; while(ready.load()!=3) std::this_thread::yield(); };
    open(0,1);
    std::thread a([&]{sync();open(1,2);}), b([&]{sync();open(2,3);}), c([&]{
        sync(); if(restart) { auto start=clock++; bool ok=l.restart(); es[3]={Kind::restart,0,start,clock++,ok}; }
        else abort(3,1);
    });
    a.join(); b.join(); c.join();
    for(unsigned id=1;id<=3;++id) abort(3+id,id);
    unsigned index=7;
    for(unsigned id=4;id<=4+limit;++id) { open(index++,id); abort(index++,id); }
    const std::vector<Event> events(es.begin(),es.begin()+index);
    if(!accepts(events,cap,limit)) {
        for(const auto& e:events) std::cerr<<static_cast<int>(e.kind)<<' '<<e.id<<' '<<e.start<<' '<<e.end<<' '<<e.ok<<'\n';
        throw std::runtime_error("no legal serialization");
    }
}
static void run() {
    controls(); unsigned cases=0;
    for(unsigned cap=1;cap<=3;++cap) for(unsigned limit=1;limit<=4;++limit)
        for(bool restart:{false,true}) for(int n=0;n<25;++n) { sample(cap,limit,restart); ++cases; }
    check(cases==600); std::cout<<"PASS bounded histories=600 controls=5 HOST_ONLY\n";
}
}
