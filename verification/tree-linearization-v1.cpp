#include "CbcTreeLedgerV1.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
using L=atto_cbc_v1::TreeLedger<2,6,2>;
static constexpr L::Parents parent{0,0,0,1,2,4};
static constexpr L::Snapshot cap{{{3,3},{2,2},{3,3},{2,2},{2,3},{3,3}}};
static constexpr std::array<L::Counts,2> q{{{2,1},{1,2}}};
static void require(bool b){if(!b)std::abort();}
struct Model {
    std::array<int,2> owner{3,-1};
    bool current=true;
    L::Snapshot debt()const {
        L::Snapshot d{};
        for(std::size_t i=0;i<2;++i)if(owner[i]>=0){
            auto n=static_cast<std::size_t>(owner[i]);
            for(;;){for(std::size_t p=0;p<2;++p)d[n][p]+=q[i][p];if(n==0)break;n=parent[n];}
        }
        return d;
    }
    bool apply(int op){
        Model next=*this;
        if(op==0){if(!current)return false;next.owner[0]=5;next.current=false;}
        else if(op==1){if(!current)return false;next.owner[0]=-1;next.current=false;}
        else{if(owner[1]>=0)return false;next.owner[1]=5;}
        auto d=next.debt();for(std::size_t n=0;n<6;++n)for(std::size_t p=0;p<2;++p)if(d[n][p]>cap[n][p])return false;
        *this=next;return true;
    }
};
struct Event{unsigned begin=0,end=0;bool ok=false;};
static bool linearizable(const std::array<Event,3>& e,const L::Snapshot& final){
    std::array<int,3> order{0,1,2};
    do{
        bool valid=true;
        for(unsigned i=0;i<3;++i)for(unsigned j=i+1;j<3;++j)
            if(e[order[j]].end<e[order[i]].begin)valid=false;
        if(!valid)continue;
        Model m;for(int op:order)if(m.apply(op)!=e[op].ok)valid=false;
        if(valid&&m.debt()==final)return true;
    }while(std::next_permutation(order.begin(),order.end()));
    return false;
}
int main(){
    unsigned cases=0,controls=0;
    // Deliberately impossible observations must fail, including an otherwise
    // legal serial outcome that contradicts a non-overlapping real-time order.
    Model m;require(m.apply(0));
    std::array<Event,3> impossible{{{1,4,true},{2,5,true},{3,6,false}}};
    require(!linearizable(impossible,m.debt()));++controls;
    std::array<Event,3> reversed{{{3,4,true},{1,2,false},{5,6,false}}};
    require(!linearizable(reversed,m.debt()));++controls;
    for(unsigned rep=0;rep<128;++rep){
        L l(parent,cap);auto a=l.reserve(3,q[0]);require(a.has_value());
        std::optional<L::Handle> moved,peer;
        std::array<Event,3> e{};std::atomic<unsigned> seq{0};std::latch ready(3),go(1);
        auto run=[&](int op){ready.count_down();go.wait();e[op].begin=seq.fetch_add(1);
            if(op==0){moved=l.transfer(*a,5);e[op].ok=moved.has_value();}
            else if(op==1)e[op].ok=l.retire(*a);
            else{peer=l.reserve(5,q[1]);e[op].ok=peer.has_value();}
            e[op].end=seq.fetch_add(1);};
        std::thread t(run,0),u(run,1),v(run,2);ready.wait();go.count_down();t.join();u.join();v.join();
        require(linearizable(e,l.used()));
        if(moved)require(l.retire(*moved));else if(!e[1].ok)require(l.retire(*a));
        if(peer)require(l.retire(*peer));
        require(l.used()==L::Snapshot{});++cases;
    }
    std::printf("CBC_TREE_LINEAR_PASS cases=%u operations=%u controls=%u\n",cases,cases*3,controls);
}
