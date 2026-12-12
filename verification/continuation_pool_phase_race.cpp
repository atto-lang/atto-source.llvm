// Real mutex fence/pool composition via test-only host adapter.
// Phase barriers impose causal order; no shared Execution object mutation.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include "MultiPoolReservationLedgerV1.hpp"
#include <array>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <thread>
using Fence=oreslang::runtime::NativeSelectContinuationFence<1>;
using Pool=atto_multi_pool_v1::Ledger<2,3>;
constexpr auto MAX=std::numeric_limits<std::uint64_t>::max();
void require(bool ok,const char* msg){if(!ok){std::cerr<<msg<<'\n';std::abort();}}
void run(bool fail){
    Pool p({MAX,MAX});
    Fence a,b;
    auto ra=p.reserve({MAX-1,2}),rb=p.reserve({1,MAX-2});
    require(ra&&rb,"initial reserve");
    auto ta=a.register_continuation(1),tb=b.register_continuation(1);
    std::barrier phases(3);
    std::array<bool,2> refund{};
    std::thread actorA([&]{
        auto e=a.try_claim(ta);require(e.valid(),"claim A");
        phases.arrive_and_wait(); // A is executing, main may STOP.
        phases.arrive_and_wait(); // A stays live until main observes debt.
        require(e.close(),"release A");
        phases.arrive_and_wait();
        phases.arrive_and_wait(); // B refunded before A final release.
        phases.arrive_and_wait(); // main verifies peer-only refund before A can refund.
        require(a.retirement_ready(),"A fence ready");
        if(!fail)refund[0]=p.acknowledge_reclaim(*ra);
        phases.arrive_and_wait();
    });
    std::thread actorB([&]{
        auto e=b.try_claim(tb);require(e.valid(),"claim B");
        phases.arrive_and_wait();
        phases.arrive_and_wait();
        require(e.close(),"release B");
        phases.arrive_and_wait();
        require(b.retirement_ready(),"B fence ready");
        refund[1]=p.acknowledge_reclaim(*rb);
        phases.arrive_and_wait();
        phases.arrive_and_wait();
        phases.arrive_and_wait();
    });
    phases.arrive_and_wait();
    require(a.close()&&b.close(),"STOP");
    require(!a.retirement_ready()&&!b.retirement_ready(),"early readiness");
    require(p.used()==Pool::Counts{MAX,MAX},"STOP lost charge");
    require(!p.reserve({1,std::nullopt}),"premature capacity");
    require(!p.reserve({std::nullopt,1}),"premature capacity");
    phases.arrive_and_wait();
    phases.arrive_and_wait();
    phases.arrive_and_wait();
    require(p.used()==Pool::Counts{MAX-1,2},"peer-only refund vector");
    require(a.retirement_ready()&&b.retirement_ready(),"logical readiness before A reclaim");
    require(!p.acknowledge_reclaim(*rb),"peer replay before A reclaim");
    auto probe=p.reserve({1,MAX-2});require(probe.has_value(),"peer capacity before A reclaim");
    require(p.used()==Pool::Counts{MAX,MAX},"peer probe vector");
    require(p.acknowledge_reclaim(*probe),"peer probe reclaim");
    require(p.used()==Pool::Counts{MAX-1,2},"peer probe restored A charge");
    phases.arrive_and_wait();
    phases.arrive_and_wait();
    actorA.join();actorB.join();
    require(refund[1]&&refund[0]==!fail,"refund result");
    require(a.retirement_ready()&&b.retirement_ready(),"final fences");
    require(!p.acknowledge_reclaim(*rb),"peer replay");
    if(!fail)require(!p.acknowledge_reclaim(*ra),"subject replay");
    require(p.used()==(fail?Pool::Counts{MAX-1,2}:Pool::Counts{0,0}),"quarantine vector");
    auto r=p.reserve({1,MAX-2});require(r.has_value(),"peer capacity reusable");
    require(!p.acknowledge_reclaim(*rb),"recycled peer identity");
    require(p.acknowledge_reclaim(*r),"probe reclaim");
    require(p.used()==(fail?Pool::Counts{MAX-1,2}:Pool::Counts{0,0}),"final charge");
}
int main(){
    for(int i=0;i<128;++i){run(false);run(true);}
    std::cout<<"NATIVE_POOL_PHASE_RACE_PASS histories=256 successful=128 quarantined=128 actors=512 peer_only_observations=256\n";
}
