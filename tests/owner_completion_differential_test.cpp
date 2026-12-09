#include "OwnerCompletionPump.hpp"
#include <array>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
static void check(bool b){if(!b)std::abort();}
struct Rng {
    std::uint32_t x;
    std::uint32_t next(){x^=x<<13;x^=x>>17;x^=x<<5;return x;}
    std::uint64_t value(){const auto hi=next();const auto lo=next();return (std::uint64_t(hi)<<32)|lo;}
};
struct Cell { unsigned phase=0; std::uint64_t generation=0,value=0;std::size_t stamp=0,ticket=0; };
template<std::size_t N> void exercise(std::uint64_t seed,unsigned trial,std::size_t& decisions,std::uint64_t& digest){
    using P=OwnerCompletionPump<N>;using R=typename P::Result;
    P p(seed);check(p.can_dispatch_here());
    std::thread foreign([&]{check(!p.can_dispatch_here());});foreign.join();
    std::array<Cell,N> slots{};
    for(std::size_t i=0;i<N;++i){slots[i].stamp=N-i;slots[i].generation=seed;}
    std::size_t stamp=N;
    std::deque<std::size_t> ready;
    std::vector<std::optional<typename P::Ticket>> tickets;
    bool sealed=false;
    Rng rng{0x9e3779b9u^std::uint32_t(N)^(trial*0x45d9f3bu)};
    const auto mix=[&](std::uint64_t v){for(unsigned i=0;i<8;++i){digest^=(v>>(i*8))&255u;digest*=1099511628211ULL;}};
    for(unsigned step=0;step<512;++step){
        if(step==480){p.seal();sealed=true;}
        const auto op=rng.next()%7;
        const auto id=tickets.empty()?0:std::size_t(rng.next())%tickets.size();
        const auto value=rng.value();
        mix(op);mix(id);mix(value);
        if(op<2){
            std::size_t chosen=N;
            if(!sealed)for(std::size_t i=0;i<N;++i)
                if(slots[i].phase==0&&slots[i].generation!=UINT64_MAX&&(chosen==N||slots[i].stamp>slots[chosen].stamp))chosen=i;
            auto actual=p.reserve();check(actual.has_value()==(chosen!=N));mix(actual.has_value());
            if(chosen!=N){auto& s=slots[chosen];s.phase=1;++s.generation;s.ticket=tickets.size();}
            tickets.push_back(actual);
        }else if(op==2||op==3){
            std::size_t chosen=N;
            for(std::size_t i=0;i<N;++i)if(slots[i].phase==1&&slots[i].ticket==id)chosen=i;
            const bool actual=id<tickets.size()&&tickets[id]&&(op==2?p.complete(*tickets[id],value):p.cancel(*tickets[id]));
            check(actual==(chosen!=N));mix(actual);
            if(chosen!=N){auto& s=slots[chosen];if(op==2){s.phase=2;s.value=value;ready.push_back(chosen);}else{s.phase=0;s.stamp=++stamp;}}
        }else{
            const auto chosen=ready.empty()?N:ready.front();
            if(chosen!=N)ready.pop_front();
            bool drained=sealed;for(auto& s:slots)drained=drained&&s.phase==0;
            const auto expected=chosen!=N?R::ran:drained?R::drained:R::timeout;
            unsigned callbacks=0;std::uint64_t delivered=0;
            const auto actual=p.run_one(0ms,[&](auto v){++callbacks;delivered=v;check(chosen!=N&&slots[chosen].value==v);
                check(!p.can_dispatch_here());check(p.run_one(0ms,[](auto){check(false);})==R::busy);
            });
            check(actual==expected&&callbacks==unsigned(chosen!=N));mix(actual==R::ran?1:actual==R::drained?2:0);mix(delivered);
            if(chosen!=N){slots[chosen].phase=0;slots[chosen].stamp=++stamp;}
            check(p.can_dispatch_here());
        }
        ++decisions;
    }
    p.seal();
    for(std::size_t id=0;id<tickets.size();++id){
        std::size_t chosen=N;for(std::size_t i=0;i<N;++i)if(slots[i].phase==1&&slots[i].ticket==id)chosen=i;
        check((tickets[id]&&p.cancel(*tickets[id]))==(chosen!=N));if(chosen!=N)slots[chosen].phase=0;
    }
    while(!ready.empty()){const auto i=ready.front();ready.pop_front();check(p.run_one(0ms,[&](auto v){check(v==slots[i].value);})==R::ran);slots[i].phase=0;}
    check(p.run_one(0ms,[](auto){check(false);})==R::drained);
}
int main(){
    std::size_t decisions=0;std::uint64_t digest=14695981039346656037ULL;
    constexpr std::array<std::uint64_t,4> seeds{0,(1ULL<<63)-2,UINT64_MAX-3,UINT64_MAX};
    for(auto seed:seeds)for(unsigned trial=0;trial<8;++trial)exercise<1>(seed,trial,decisions,digest);
    for(auto seed:seeds)for(unsigned trial=0;trial<8;++trial)exercise<2>(seed,trial,decisions,digest);
    for(auto seed:seeds)for(unsigned trial=0;trial<8;++trial)exercise<4>(seed,trial,decisions,digest);
    for(auto seed:seeds)for(unsigned trial=0;trial<8;++trial)exercise<8>(seed,trial,decisions,digest);
    OwnerCompletionPump<1> p;auto t=p.reserve();check(t.has_value()&&p.complete(*t,1));
    try{p.run_one(0ms,[&](auto){check(!p.can_dispatch_here());throw std::runtime_error("callback");});check(false);}catch(const std::runtime_error&){}
    check(p.can_dispatch_here());check(decisions==65536);
    std::cout<<"NATIVE_OWNER_DIFFERENTIAL_PASS decisions="<<decisions<<" scenarios=128 digest="<<std::hex<<digest<<"\n";
}
