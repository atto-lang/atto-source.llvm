#include "OwnerCompletionPump.hpp"
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
static void check(bool ok){if(!ok)std::abort();}
struct CallbackFailure {};
struct Counts { unsigned rounds=0, full=0, stale=0, deliveries=0, unwinds=0; };

template<std::size_t N> static void exercise(Counts& c){
    using P=OwnerCompletionPump<N>;using R=typename P::Result;
    P pump;
    for(unsigned round=0;round<128;++round){
        std::vector<typename P::Ticket> tickets;
        for(std::size_t i=0;i<N;++i){auto t=pump.reserve();check(t.has_value());tickets.push_back(*t);}
        check(!pump.reserve());++c.full;
        for(std::size_t i=0;i<N;++i)check(pump.complete(tickets[i],i));
        check(!pump.reserve());++c.full;
        const bool fail=(round%2)==1;
        bool entered=false,unwound=false;
        try {
            check(pump.run_one(0ms,[&](auto v){
                check(v==0);entered=true;++c.deliveries;
                // The callback cannot release its slot before returning, even
                // when another producer attempts admission and settlement.
                std::thread producer([&]{
                    check(!pump.reserve());
                    check(!pump.complete(tickets[0],99));
                    check(!pump.cancel(tickets[0]));
                });
                producer.join();++c.full;c.stale+=2;
                check(pump.run_one(0ms,[](auto){check(false);})==R::busy);
                if(fail)throw CallbackFailure{};
            })==R::ran);
        }catch(const CallbackFailure&){unwound=true;++c.unwinds;}
        check(entered&&unwound==fail);
        auto replacement=pump.reserve();check(replacement.has_value());
        check(!pump.complete(tickets[0],99));check(!pump.cancel(tickets[0]));c.stale+=2;
        check(!pump.reserve());++c.full;
        check(pump.complete(*replacement,N));
        for(std::size_t i=1;i<=N;++i){
            check(pump.run_one(0ms,[&](auto v){check(v==i);++c.deliveries;})==R::ran);
        }
        check(pump.run_one(0ms,[](auto){check(false);})==R::timeout);
        ++c.rounds;
    }
    pump.seal();check(pump.run_one(0ms,[](auto){check(false);})==R::drained);
}
int main(){
    Counts c;exercise<1>(c);exercise<2>(c);exercise<8>(c);
    check(c.rounds==384&&c.full==1536&&c.stale==1536&&c.deliveries==1792&&c.unwinds==192);
    std::cout<<"THEATRE_NATIVE_RETIREMENT_PASS rounds="<<c.rounds<<" full_denials="<<c.full
             <<" stale_denials="<<c.stale<<" deliveries="<<c.deliveries<<" unwinds="<<c.unwinds<<'\n';
}
