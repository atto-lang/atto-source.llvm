#include "ActorRetirementLedgerV1.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>
using Ledger=atto::host::ActorRetirementLedgerV1;
static std::atomic<std::size_t> allocations{0};
void* operator new(std::size_t n) {
    if(auto* p=std::malloc(n?n:1)){++allocations;return p;}throw std::bad_alloc();
}
void operator delete(void* p) noexcept {std::free(p);}
void operator delete(void* p,std::size_t) noexcept {std::free(p);}
void check(bool b){if(!b)throw std::logic_error("ledger invariant");}
void equal(Ledger::Stats a,Ledger::Stats b){check(a.handlers==b.handlers&&a.io==b.io&&a.callbacks==b.callbacks&&a.closing==b.closing&&a.retired==b.retired);}
template<class F>void deny(F f,const char* message){try{f();}catch(const std::logic_error& e){check(std::string(e.what())==message);return;}throw std::logic_error("expected denial");}
struct Record { Ledger::Ticket token; int stage; };
int main(){
    for(unsigned seed=1;seed<=2048;++seed){
        std::uint32_t rng=seed;auto rand=[&](unsigned n){rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;return rng%n;};
        Ledger l(3),other(1);auto foreign=other.begin_handler();std::vector<Record> records;
        bool closing=false,retired=false;
        for(unsigned i=0;i<64;++i){
            unsigned op=i==40?5:rand(7);
            std::size_t live=0;for(auto& x:records)live+=x.stage!=0;
            auto before=l.stats();bool rejected=false;
            // Keep the selected oracle record by index, not by matching payload.
            std::size_t index=records.empty()?0:rand(records.size());
            auto r=records.empty()?Record{foreign,0}:records[index];
            switch(op){
            case 0:if(closing||live==3){deny([&]{(void)l.begin_handler();},closing?"closing":"full");rejected=true;}else records.push_back({l.begin_handler(),1});break;
            case 1:if(r.stage!=1||live==3){deny([&]{(void)l.launch_io(r.token);},r.stage!=1?"obligation":"full");rejected=true;}else records.push_back({l.launch_io(r.token),2});break;
            case 2:if(r.stage!=2){deny([&]{l.complete_io(r.token);},"obligation");rejected=true;}else{l.complete_io(r.token);records[index].stage=3;}break;
            case 3:if(r.stage!=3){deny([&]{l.start_callback(r.token);},"obligation");rejected=true;}else{l.start_callback(r.token);records[index].stage=1;}break;
            case 4:if(r.stage!=1){deny([&]{l.finish_handler(r.token);},"obligation");rejected=true;}else{l.finish_handler(r.token);records[index].stage=0;}break;
            case 5:l.close();closing=true;break;
            case 6:{bool expected=closing&&live==0;check(l.try_retire()==expected);if(expected)retired=true;break;}
            }
            if(rejected)equal(l.stats(),before);
            Ledger::Stats expected{0,0,0,closing,retired};for(auto& x:records){if(x.stage==1)++expected.handlers;else if(x.stage==2)++expected.io;else if(x.stage==3)++expected.callbacks;}equal(l.stats(),expected);
        }
    }
    // Reuse a physical slot without reusing ticket identity; successful hot path
    // performs no observed operator-new allocation after construction.
    Ledger l(2);auto stale=l.begin_handler();l.finish_handler(stale);
    auto before=allocations.load();
    for(unsigned i=0;i<65536;++i){auto h=l.begin_handler();auto t=l.launch_io(h);l.finish_handler(h);l.complete_io(t);l.start_callback(t);l.finish_handler(t);}
    check(allocations.load()==before);auto live=l.begin_handler();deny([&]{l.finish_handler(stale);},"obligation");l.finish_handler(live);l.close();check(l.try_retire());
    // The old ticket keeps only identity, never the ledger backing storage.
    Ledger replacement(1);auto fresh=replacement.begin_handler();deny([&]{replacement.finish_handler(stale);},"obligation");replacement.finish_handler(fresh);
    for(unsigned i=0;i<256;++i){
        Ledger r(2);auto h=r.begin_handler(),t=r.launch_io(h);r.close();r.finish_handler(h);
        std::atomic<bool> go{false};std::atomic<unsigned> wins{0},denials{0};
        auto complete=[&]{while(!go.load())std::this_thread::yield();try{r.complete_io(t);++wins;}catch(const std::logic_error& e){check(std::string(e.what())=="obligation");++denials;}};
        std::thread a(complete),b(complete),c([&]{while(!go.load())std::this_thread::yield();check(!r.try_retire());});
        go=true;a.join();b.join();c.join();check(wins==1&&denials==1&&!r.try_retire());r.start_callback(t);check(!r.try_retire());r.finish_handler(t);check(r.try_retire());
    }
    std::cout<<"NATIVE_RETIREMENT_LEDGER_PASS|histories=2048|transitions=131072|reuse=65536|races=256|guest=no\n";
}
