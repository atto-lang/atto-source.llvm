// Standalone prototype, not an Atto production-runtime proof.
// g++ -std=c++20 -O2 -pthread continuation_cas_history.cpp -o check && ./check
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <set>
#include <thread>
#include <vector>

enum Op { Pin, Release0, Release1, Retire, Reclaim, Close };
enum Fault { None, Replay, EarlyReclaim, LatePin };
struct State { unsigned phase=1, issued=0, mask=0, closed=0; };
unsigned pack(State s) { return s.phase | (s.issued<<2) | (s.mask<<4) | (s.closed<<6); }
State unpack(unsigned x) { return {x&3,(x>>2)&3,(x>>4)&3,(x>>6)&1}; }
struct Ledger {
    std::atomic<unsigned> word{pack({})};
    int run(Op op, Fault fault=None) {
        unsigned old=word.load(std::memory_order_acquire);
        for (;;) {
            State s=unpack(old); int result=-1;
            switch(op) {
                case Pin: if((s.phase==1||(fault==LatePin&&s.phase==2))&&!s.closed&&s.issued<2) { result=int(s.issued); s.mask|=1u<<s.issued++; } break;
                case Release0: case Release1: {
                    unsigned id=unsigned(op)-unsigned(Release0), bit=1u<<id;
                    if((s.phase==1||s.phase==2)&&((s.mask&bit)||(fault==Replay&&id<s.issued))) {s.mask&=~bit;result=1;} break;
                }
                case Retire: if(s.phase==1){s.phase=2;result=1;} break;
                case Reclaim: if(s.phase==2&&(!s.mask||fault==EarlyReclaim)){s.phase=3;s.mask=0;result=1;} break;
                case Close: if(!s.closed){s.closed=1;result=1;} break;
            }
            if(result==-1) return result;
            if(word.compare_exchange_weak(old,pack(s),std::memory_order_acq_rel,std::memory_order_acquire)) return result;
        }
    }
};
// Independent sequential oracle: set membership rather than packed bit transitions.
struct Spec {
    unsigned issued=0; bool retired=false, reclaimed=false, closed=false; std::set<unsigned> pins;
    int run(Op op) {
        if(op==Close) {if(closed)return -1;closed=true;return 1;}
        if(reclaimed)return -1;
        if(op==Pin) {if(retired||closed||issued==2)return -1;pins.insert(issued);return int(issued++);}
        if(op==Release0||op==Release1) return pins.erase(unsigned(op)-unsigned(Release0))?1:-1;
        if(op==Retire&&!retired){retired=true;return 1;}
        if(op==Reclaim&&retired&&pins.empty()){reclaimed=true;return 1;}
        return -1;
    }
    unsigned encoded() const {unsigned m=0;for(auto id:pins)m|=1u<<id;return pack({reclaimed?3u:retired?2u:1u,issued,m,unsigned(closed)});}
};
struct Event {Op op; unsigned begin=0,end=0;int result=-1;};
bool linearizable(const std::array<Event,6>& h,unsigned final,unsigned done=0,Spec s={}) {
    if(done==63)return s.encoded()==final;
    for(unsigned i=0;i<h.size();++i){
        if(done&(1u<<i))continue;
        bool eligible=true;
        for(unsigned j=0;j<h.size();++j)if(!(done&(1u<<j))&&h[j].end<h[i].begin)eligible=false;
        if(!eligible)continue;
        Spec t=s;if(t.run(h[i].op)==h[i].result&&linearizable(h,final,done|(1u<<i),t))return true;
    }
    return false;
}
bool run(std::array<Op,6> ops,Fault fault,bool concurrent) {
    Ledger l;std::array<Event,6> h{};std::atomic<unsigned> clock{0};std::atomic<unsigned> ready{0};
    auto execute=[&](unsigned i){h[i].op=ops[i];h[i].begin=clock.fetch_add(1);h[i].result=l.run(ops[i],fault);h[i].end=clock.fetch_add(1);};
    if(concurrent){
        std::array<std::thread,3> workers;
        for(unsigned t=0;t<3;++t)workers[t]=std::thread([&,t]{ready.fetch_add(1);while(ready.load()!=3)std::this_thread::yield();execute(2*t);std::this_thread::yield();execute(2*t+1);});
        for(auto& t:workers)t.join();
    }else for(unsigned i=0;i<6;++i)execute(i);
    return linearizable(h,l.word.load());
}
int main(){
    std::array<Op,6> ops{Pin,Pin,Release0,Release1,Retire,Reclaim};
    unsigned rounds=0;do{for(unsigned r=0;r<2;++r){if(!run(ops,None,true))return 1;++rounds;}}while(std::next_permutation(ops.begin(),ops.end()));
    ops={Pin,Release0,Release0,Retire,Reclaim,Close};
    std::sort(ops.begin(),ops.end());
    do{if(!run(ops,None,true))return 1;++rounds;}while(std::next_permutation(ops.begin(),ops.end()));
    ops={Pin,Release0,Release0,Retire,Reclaim,Close};
    if(!run(ops,None,false)||run(ops,Replay,false))return 2;
    ops={Pin,Retire,Reclaim,Release0,Reclaim,Close};
    if(!run(ops,None,false)||run(ops,EarlyReclaim,false))return 3;
    ops={Retire,Pin,Release0,Reclaim,Close,Pin};
    if(!run(ops,None,false)||run(ops,LatePin,false))return 4;
    std::cout<<"concurrent histories="<<rounds<<" sequential controls=3 mutations=3/3\n";
}
