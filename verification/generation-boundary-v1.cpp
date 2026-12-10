#include "CbcTreeLedgerV1.hpp"
#include <cstdlib>
#include <cstdio>
static void require(bool ok){if(!ok)std::abort();}
template<std::uint64_t Limit>
static unsigned exercise(){
    using L=atto_cbc_v1::TreeLedger<1,2,1,Limit>;
    constexpr typename L::Parents parents{0,0};
    constexpr typename L::Snapshot cap{{{1},{1}}};
    unsigned transitions=0;
    for(std::uint64_t split=1;split<Limit;++split){
        L l(parents,cap);L foreign(parents,cap);
        auto h=l.reserve(0,{1});require(h.has_value());++transitions;
        auto f=foreign.reserve(0,{1});require(f.has_value());
        require(!l.retire(*f));require(foreign.retire(*f));
        for(std::uint64_t g=1;g<split;++g){
            auto old=*h;require(l.retire(old));++transitions;
            h=l.reserve(0,{1});require(h.has_value());++transitions;
            require(!l.retire(old));require(!l.transfer(old,1));
        }
        std::size_t node=0;
        for(std::uint64_t g=split;g<Limit-1;++g){
            auto old=*h;node=1-node;h=l.transfer(old,node);require(h.has_value());++transitions;
            require(!l.retire(old));require(!l.transfer(old,1-node));
        }
        auto before=l.used();require(!l.transfer(*h,1-node));require(l.used()==before);
        require(l.close_subtree(0));
        require(l.wait_until_drained(0,L::Clock::now())==L::Drain::pending);
        auto old=*h;require(l.retire(old));++transitions;
        require(l.used()==typename L::Snapshot{});
        require(l.wait_until_drained(0,L::Clock::now())==L::Drain::drained);
        require(!l.retire(old));require(!l.transfer(old,1-node));require(!l.reserve(0,{1}));
        // Separately observe exhaustion without a closed admission gate.
        L open(parents,cap);
        for(std::uint64_t g=1;g<Limit;++g){auto r=open.reserve(0,{0});require(r.has_value());require(open.retire(*r));transitions+=2;}
        require(!open.reserve(0,{0}));require(open.used()==typename L::Snapshot{});
    }
    return transitions;
}
int main(){
    unsigned n=exercise<2>()+exercise<3>()+exercise<4>()+exercise<7>()+exercise<16>()+exercise<63>();
    std::printf("CBC_GENERATION_BOUNDARY_PASS limits=6 transitions=%u\n",n);
}
