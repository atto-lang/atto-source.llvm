#include "OwnerCompletionPump.hpp"
#include <cstdlib>
#include <iostream>
#include <limits>
#include <optional>
#include <array>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
static void check(bool b){if(!b)std::abort();}
int main(){
    using P=OwnerCompletionPump<1>;using R=P::Result;
    try{OwnerCompletionPump<1,2> invalid(3);(void)invalid;check(false);}catch(const std::invalid_argument&){}
    P signed_boundary((std::uint64_t(1)<<63)-2);
    auto a=signed_boundary.reserve();check(a.has_value()&&signed_boundary.cancel(*a));
    auto b=signed_boundary.reserve();check(b.has_value()&&!signed_boundary.complete(*a,1)&&signed_boundary.cancel(*b));
    auto c=signed_boundary.reserve();check(c.has_value()&&signed_boundary.complete(*c,42));
    check(signed_boundary.run_one(0ms,[](auto v){check(v==42);})==R::ran);
    using Q=OwnerCompletionPump<2>;constexpr auto max=std::numeric_limits<std::uint64_t>::max();
    Q exhausted(max-1);auto x=exhausted.reserve(),y=exhausted.reserve();
    check(x.has_value()&&y.has_value()&&!exhausted.reserve());
    check(exhausted.cancel(*x)&&exhausted.complete(*y,7));check(!exhausted.reserve());
    check(exhausted.run_one(0ms,[](auto v){check(v==7);})==Q::Result::ran);
    check(!exhausted.reserve()&&!exhausted.complete(*x,9)&&!exhausted.cancel(*y));
    exhausted.seal();check(exhausted.run_one(0ms,[](auto){check(false);})==Q::Result::drained);
    Q none(max);check(!none.reserve());none.seal();check(none.run_one(0ms,[](auto){check(false);})==Q::Result::drained);
    // Seeded FIFO must preserve balanced reuse all the way to retirement.
    using S=OwnerCompletionPump<3,3>;S seeded(1);
    for(unsigned i=0;i<3;++i){auto t=seeded.reserve();check(t.has_value());check(seeded.cancel(*t));}
    std::array<std::optional<S::Ticket>,3> last{};
    for(auto& t:last){t=seeded.reserve();check(t.has_value());}
    check(!seeded.reserve());
    for(const auto& t:last)check(seeded.cancel(*t));
    check(!seeded.reserve());seeded.seal();
    check(seeded.run_one(0ms,[](auto){check(false);})==S::Result::drained);
    using B=OwnerCompletionPump<64>;B pump;
    std::array<std::optional<B::Ticket>,64> old{},tickets{};
    for(unsigned round=0;round<1024;++round){
        for(unsigned i=0;i<64;++i){
            tickets[i]=pump.reserve();check(tickets[i].has_value());
            if(old[i])check(!pump.complete(*old[i],99)&&!pump.cancel(*old[i]));
        }
        check(!pump.reserve());
        for(unsigned i=0;i<64;++i){if(i%2==0)check(pump.cancel(*tickets[i]));else check(pump.complete(*tickets[i],i));}
        for(unsigned i=1;i<64;i+=2)check(pump.run_one(0ms,[i](auto v){check(v==i);})==B::Result::ran);
        old=tickets;
    }
    pump.seal();check(pump.run_one(0ms,[](auto){check(false);})==B::Result::drained);
    std::cout<<"OWNER_FREE_INDEX_PASS reservations=65536 boundary_cases=3\n";
}
