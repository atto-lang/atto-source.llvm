#include "OwnerCompletionPump.hpp"
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <thread>
#include <vector>
using oreslang::runtime::OwnerCompletionPump;
using namespace std::chrono_literals;
static void check(bool ok){if(!ok)std::abort();}
struct CallbackFault {};
// Deliberate host-only barrier, not a supported blocking guest policy.
// Producer operations occur strictly between physical entry and release.
template<std::size_t N> static unsigned verify(){
    using P=OwnerCompletionPump<N,2>;
    using R=typename P::Result;
    unsigned cases=0;
    for(bool last:{false,true})for(bool fault:{false,true})
    for(bool seal:{false,true})for(unsigned repeat=0;repeat<64;++repeat){
        P p;
        auto snapshot=[&](std::size_t free,std::size_t reserved,std::size_t ready,std::size_t running,std::size_t retired,bool sealed){
            const auto s=p.resource_snapshot();
            check(s.capacity==N&&s.free==free&&s.reserved==reserved&&s.ready==ready&&s.running==running&&s.retired==retired&&s.sealed==sealed);
            check(s.drained==(sealed&&reserved+ready+running==0));
        };
        if(last){for(std::size_t i=0;i<N;++i){auto t=p.reserve();check(t.has_value()&&p.cancel(*t));}}
        auto first=p.reserve();check(first.has_value()&&p.complete(*first,7));
        std::promise<void> entered,finished;
        auto entry=entered.get_future(),done=finished.get_future();
        std::thread producer([&]{
            check(entry.wait_for(5s)==std::future_status::ready);
            snapshot(N-1,0,0,1,0,false);
            check(!p.can_dispatch_here());
            check(p.run_one(0ms,[](auto){check(false);})==R::foreign);
            std::vector<typename P::Ticket> other;
            for(std::size_t i=1;i<N;++i){auto t=p.reserve();check(t.has_value());other.push_back(*t);}
            snapshot(0,N-1,0,1,0,false);
            check(!p.reserve()); // running slot still charged
            check(!p.cancel(*first)&&!p.complete(*first,99));
            if(seal)p.seal();
            for(std::size_t i=0;i<other.size();++i)check(p.complete(other[i],8+i));
            snapshot(0,0,N-1,1,0,seal);
            check(!p.reserve()); // ready slots remain charged too
            finished.set_value();
        });
        try{
            auto r=p.run_one(0ms,[&](auto value){
                check(value==7&&!p.can_dispatch_here());entered.set_value();
                check(done.wait_for(5s)==std::future_status::ready);
                snapshot(0,0,N-1,1,0,seal);
                check(!p.reserve());
                check(p.run_one(0ms,[](auto){check(false);})==R::busy);
                if(fault)throw CallbackFault{};
            });
            check(!fault&&r==R::ran);
        }catch(const CallbackFault&){check(fault);}
        producer.join();check(p.can_dispatch_here());
        snapshot(last?0:1,0,N-1,0,last?1:0,seal);
        check(!p.cancel(*first)&&!p.complete(*first,99));
        auto recycled=p.reserve();
        check(recycled.has_value()==(!last&&!seal));
        if(recycled){check(!p.cancel(*first)&&!p.complete(*first,99));check(p.cancel(*recycled));}
        for(std::size_t i=1;i<N;++i)check(p.run_one(0ms,[&](auto v){check(v==7+i);})==R::ran);
        p.seal();check(p.run_one(0ms,[](auto){check(false);})==R::drained);
        // The recycled probe may exhaust one additional slot when it ran.
        const auto terminal=p.resource_snapshot();check(terminal.drained&&terminal.sealed&&terminal.running==0&&terminal.reserved==0&&terminal.ready==0&&terminal.free+terminal.retired==N);
        if(last)check(terminal.retired==N);
        ++cases;
    }
    return cases;
}
int main(){
    const unsigned cases=verify<1>()+verify<2>()+verify<4>();
    check(cases==1536);
    std::cout<<"OWNER_ACTIVE_SNAPSHOT_OVERLAP_PASS cases="<<cases<<"\n";
}
