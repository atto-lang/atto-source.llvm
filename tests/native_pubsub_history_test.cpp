#include "NativePubSubSlotLedger.hpp"
#include <array>
#include <atomic>
#include <iostream>
#include <thread>
#include <algorithm>
using L=oreslang::runtime::detail::NativePubSubSlotLedger;
struct Change { unsigned id,expected,replacement,version; };
struct Op { unsigned kind=0,owner=0,n=0; std::array<Change,2> c{}; unsigned begin=0,end=0; bool ok=false; std::size_t slots=0,bytes=0; };
struct State { std::array<unsigned,2> bytes{},version{}; std::array<bool,2> live{true,true}; };
static unsigned sum(const State& s){return s.bytes[0]+s.bytes[1];}
static unsigned slots(const State& s){return unsigned(s.live[0])+unsigned(s.live[1]);}
static bool step(State& s,const Op& o){
    if(o.kind==2)return o.slots==slots(s)&&o.bytes==sum(s);
    if(o.kind==1){unsigned id=o.c[0].id;bool ok=o.owner==0&&s.live[id];if(ok){s.live[id]=false;s.bytes[id]=0;}return ok==o.ok;}
    State next=s;bool ok=o.owner==0;
    for(unsigned i=0;i<o.n;++i){const auto& c=o.c[i];if(!s.live[c.id]||s.bytes[c.id]!=c.expected||s.version[c.id]!=c.version||s.version[c.id]>=3||(i&&c.id==o.c[0].id))ok=false;next.bytes[c.id]=c.replacement;++next.version[c.id];}
    ok=ok&&sum(next)<=3;if(ok)s=next;return ok==o.ok;
}
static bool search(const std::array<Op,6>& ops,State s,unsigned mask,std::size_t finalSlots,std::size_t finalBytes,unsigned& visits){
    ++visits;if(mask==63)return slots(s)==finalSlots&&sum(s)==finalBytes;
    for(unsigned i=0;i<6;++i){if(mask&(1u<<i))continue;bool ready=true;for(unsigned j=0;j<6;++j)if(!(mask&(1u<<j))&&ops[j].end<ops[i].begin)ready=false;if(!ready)continue;State next=s;if(step(next,ops[i])&&search(ops,next,mask|(1u<<i),finalSlots,finalBytes,visits))return true;}return false;
}
static void check(bool b){if(!b)throw std::logic_error("nonlinearizable history");}
int main(){
    unsigned visited=0,overlapping=0,accepted=0,rejected=0;
    for(unsigned i=0;i<512;++i){
        L ledger(2,2,3,3);auto a=L::make_owner(),b=L::make_owner();std::array<L::Receipt,2> receipts{ledger.reserve(a,1,1,1),ledger.reserve(a,2,1,1)};
        std::array<Op,6> ops{};
        ops[0].n=2;ops[0].c={Change{0,0,1,0},Change{1,0,2,0}};
        ops[1].n=1;ops[1].c[0]={0,0,2,0};
        ops[2].n=1;ops[2].c[0]={0,1,0,1};
        ops[3].kind=1;ops[3].c[0].id=i%2;
        ops[4].kind=2;
        ops[5].n=1;ops[5].owner=i%3==0?1:0;ops[5].c[0]={1,2,0,1};
        std::rotate(ops.begin(),ops.begin()+i%6,ops.end());
        std::atomic<unsigned> clock{0},ready{0},entered{0};
        auto run=[&](unsigned k){++ready;while(ready.load()!=3)std::this_thread::yield();for(unsigned j=0;j<2;++j){auto& o=ops[2*k+j];o.begin=++clock;if(!j){++entered;while(entered.load()!=3)std::this_thread::yield();}if(o.kind==2){auto u=ledger.usage();o.slots=u.slots;o.bytes=u.bytes;}else if(o.kind==1){o.ok=ledger.release(o.owner?b:a,receipts[o.c[0].id]);}else{std::array<L::ByteChange,2> changes{};for(unsigned z=0;z<o.n;++z){auto c=o.c[z];changes[z]={receipts[c.id],c.expected,c.replacement,c.version};}o.ok=ledger.try_replace_bytes(o.owner?b:a,changes.data(),o.n);}o.end=++clock;}};
        std::thread x(run,0),y(run,1),z(run,2);x.join();y.join();z.join();
        auto u=ledger.usage();check(search(ops,State{},0,u.slots,u.bytes,visited));
        for(unsigned j=0;j<6;++j){if(ops[j].kind!=2){if(ops[j].ok)++accepted;else ++rejected;}for(unsigned k=j+1;k<6;++k)if(ops[j].begin<ops[k].end&&ops[k].begin<ops[j].end)++overlapping;}
    }
    std::array<Op,6> impossible{};for(unsigned j=0;j<6;++j){impossible[j].kind=2;impossible[j].slots=2;impossible[j].bytes=j==3?1:0;impossible[j].begin=j*2+1;impossible[j].end=j*2+2;}unsigned negative=0;check(!search(impossible,State{},0,2,0,negative));
    std::cout<<"HISTORY_PASS histories=512 operations=3072 accepted="<<accepted<<" rejected="<<rejected<<" overlapping_pairs="<<overlapping<<" search_nodes="<<visited<<" impossible_control=1\n";
}
