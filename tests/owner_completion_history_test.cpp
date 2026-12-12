#include "OwnerCompletionPump.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>
using oreslang::runtime::OwnerCompletionPump;
using namespace std::chrono_literals;
static void check(bool ok){if(!ok)std::abort();}
enum Op { complete_a,complete_b,cancel_a,cancel_b,seal };
struct Event { Op op; unsigned begin=0,end=0; bool result=false; };
struct History { std::array<Event,3> events; std::array<bool,2> cleanup; std::vector<std::uint64_t> drained; };
// Two tickets are reserved before the history. The owner drains only after
// all calls return. This oracle does not model concurrent reserve or drain.
static bool matches(const History& h){
    std::array<unsigned,3> order{0,1,2};
    do {
        bool consistent=true;
        for(unsigned i=0;i<3;++i)for(unsigned j=i+1;j<3;++j)
            if(h.events[order[j]].end<h.events[order[i]].begin)consistent=false;
        if(!consistent)continue;
        std::array<bool,2> reserved{true,true};
        std::vector<std::uint64_t> fifo;
        for(unsigned i:order){
            const auto& e=h.events[i];bool expected=true;
            if(e.op!=seal){
                const unsigned slot=(e.op==complete_a||e.op==cancel_a)?0:1;
                expected=reserved[slot];
                if(expected){reserved[slot]=false;if(e.op==complete_a||e.op==complete_b)fifo.push_back(100+i);}
            }
            if(expected!=e.result){consistent=false;break;}
        }
        if(consistent&&reserved==h.cleanup&&fifo==h.drained)return true;
    }while(std::next_permutation(order.begin(),order.end()));
    return false;
}
int main(){
    unsigned histories=0,overlapping=0;
    for(unsigned repeat=0;repeat<8;++repeat)
    for(unsigned a=0;a<5;++a)for(unsigned b=0;b<5;++b)for(unsigned c=0;c<5;++c){
        OwnerCompletionPump<2> p;
        auto x=p.reserve(),y=p.reserve();check(x&&y);
        History h{{Event{static_cast<Op>(a)},Event{static_cast<Op>(b)},Event{static_cast<Op>(c)}},{},{}};
        std::atomic<unsigned> clock{0},arrived{0};std::atomic<bool> go{false};
        std::array<std::thread,3> workers;
        for(unsigned i=0;i<3;++i)workers[i]=std::thread([&,i]{
            auto& e=h.events[i];arrived.fetch_add(1);
            while(!go.load())std::this_thread::yield();
            e.begin=clock.fetch_add(1)+1;
            if((i+repeat)%2==0)std::this_thread::yield();
            switch(e.op){
            case complete_a:e.result=p.complete(*x,100+i);break;
            case complete_b:e.result=p.complete(*y,100+i);break;
            case cancel_a:e.result=p.cancel(*x);break;
            case cancel_b:e.result=p.cancel(*y);break;
            case seal:p.seal();e.result=true;break;
            }
            e.end=clock.fetch_add(1)+1;
        });
        while(arrived.load()!=3)std::this_thread::yield();
        go.store(true);for(auto& w:workers)w.join();
        p.seal();check(!p.reserve());
        h.cleanup={p.cancel(*x),p.cancel(*y)};
        for(;;){auto r=p.run_one(0ms,[&](auto value){h.drained.push_back(value);});if(r==decltype(p)::Result::drained)break;check(r==decltype(p)::Result::ran&&h.drained.size()<=2);}
        check(matches(h));++histories;
        for(unsigned i=0;i<3;++i)for(unsigned j=i+1;j<3;++j)
            if(h.events[i].begin<h.events[j].end&&h.events[j].begin<h.events[i].end)++overlapping;
    }
    // Negative histories must be rejected, independently of actual scheduling.
    History double_win{{Event{complete_a,1,4,true},Event{cancel_a,2,5,true},Event{seal,3,6,true}},{false,true},{100}};
    check(!matches(double_win));
    History reverse_fifo{{Event{complete_a,1,2,true},Event{complete_b,3,4,true},Event{seal,5,6,true}},{false,false},{101,100}};
    check(!matches(reverse_fifo));
    History lost_completion=reverse_fifo;lost_completion.drained={100};check(!matches(lost_completion));
    check(overlapping>0);
    std::cout<<"OWNER_HISTORY_PASS histories="<<histories<<" operations="<<3*histories<<" overlapping_pairs="<<overlapping<<" negative_controls=3\n";
}
