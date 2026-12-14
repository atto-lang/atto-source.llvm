// Real native fence: three-way close/claim/release races and foreign-owner identity.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <array>
#include <barrier>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <optional>
#include <thread>

namespace {
using Fence=oreslang::runtime::NativeSelectContinuationFence<2>;
using A=Fence::AdmissionStatus;
using G=Fence::AdvanceStatus;
void check(bool x){if(!x)std::abort();}
constexpr unsigned rounds=4000;
struct Harness {
    std::optional<Fence> f, peer;
    Fence::Ticket first, pending, foreign, alias;
    Fence::Execution retained, claimed;
    bool closed=false, released=false;
    std::barrier<> start{4}, done{4};
    void worker(unsigned k){
        for(unsigned i=0;i<rounds;++i){
            start.arrive_and_wait();
            if(k==0)closed=f->close();
            else if(k==1)claimed=f->try_claim(pending);
            else released=retained.close();
            done.arrive_and_wait();
        }
    }
    void run(){
        std::thread a([&]{worker(0);}),b([&]{worker(1);}),c([&]{worker(2);});
        unsigned claimed_before_close=0;
        for(unsigned i=0;i<rounds;++i){
            f.emplace(1);peer.emplace(1);
            first=f->register_continuation(1);
            foreign=peer->register_continuation(1);
            // Identical generation and first logical ticket number, different
            // control blocks. Neither fence may consume the other's ticket.
            check(!f->try_claim(foreign).valid());
            check(!peer->try_claim(first).valid());
            check(first.active()&&foreign.active());
            retained=f->try_claim(first);check(retained.valid());
            pending=f->register_continuation(1);alias=pending;
            check(f->try_register_continuation(1).status==A::capacity_exhausted);
            closed=false;released=false;
            start.arrive_and_wait();done.arrive_and_wait();
            check(closed&&released&&f->closed()&&!retained.valid());
            check(!pending.active()&&!alias.active()&&!alias.close());
            check(f->pending_tickets()==0);
            check(f->executing()==unsigned(claimed.valid()));
            check(f->retirement_ready()!=claimed.valid());
            check(f->try_advance(1)==G::closed);
            check(foreign.active()&&peer->pending_tickets()==1);
            if(claimed.valid()){++claimed_before_close;check(claimed.close());}
            check(f->retirement_ready());
            check(peer->try_claim(foreign).valid());
            check(peer->executing()==0); // temporary lease destructed
            check(peer->close()&&peer->retirement_ready());
            first={};pending={};alias={};foreign={};peer.reset();f.reset();
        }
        a.join();b.join();c.join();
        std::cout<<"THREE_WAY_FENCE_PASS histories="<<rounds<<" claimed_before_close="<<claimed_before_close<<"\n";
    }
};
void exhausted_generation(){
    const auto max=std::numeric_limits<std::uint64_t>::max();
    Fence f(max);auto pending=f.register_continuation(max);
    check(f.try_advance(max)==G::generation_exhausted);
    check(f.generation()==max&&pending.active()&&f.pending_tickets()==1);
    auto lease=f.try_claim(pending);check(lease.valid());
    check(f.try_advance(max)==G::execution_retained);
    check(lease.close());
    check(f.try_advance(max)==G::generation_exhausted);
    check(f.generation()==max&&!pending.active()&&f.executing()==0);
    check(f.close()&&f.retirement_ready());
}
}
int main(){Harness h;h.run();exhausted_generation();}
