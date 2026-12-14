// Shared bounded host differential: three pre-registered continuation tickets.
// Not a guest ABI, arbitrary concurrency, or allocator/zero-GC proof.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
using Fence = oreslang::runtime::NativeSelectContinuationFence<3>;
enum class Phase { pending, running, retired, cancelled };
void require(bool v) { if (!v) std::abort(); }
struct Counts {
    std::uint64_t histories=0, steps=0, claims=0, cancellations=0, releases=0,
        advances=0, blocked_advances=0, closes=0, denials=0, retained_closed=0;
};
int main() {
    constexpr unsigned alphabet=11, depth=5, words=161051;
    Counts c;
    for(unsigned word=0;word<words;++word) {
        Fence f(1);
        std::array<Fence::Ticket,3> tickets{};
        std::array<Fence::Execution,3> leases{};
        std::array<Phase,3> p{Phase::pending,Phase::pending,Phase::pending};
        bool closed=false;
        std::uint64_t gen=1;
        for(auto& ticket:tickets) ticket=f.register_continuation(1);
        auto count=[&](Phase s){unsigned n=0;for(auto x:p)n+=x==s;return n;};
        auto cancel_pending=[&](){for(auto& x:p)if(x==Phase::pending)x=Phase::cancelled;};
        auto verify=[&](){
            require(f.generation()==gen && f.closed()==closed);
            require(f.pending_tickets()==count(Phase::pending));
            require(f.executing()==count(Phase::running));
            require(f.pending_tickets()+f.executing()<=3);
            require(f.retirement_ready()==(closed && count(Phase::running)==0));
            for(unsigned i=0;i<3;++i) {
                require(tickets[i].active()==(p[i]==Phase::pending));
                require(leases[i].valid()==(p[i]==Phase::running));
                if(leases[i].valid()) require(leases[i].generation()==1);
            }
            if(closed && count(Phase::running)) ++c.retained_closed;
        };
        verify();
        auto digits=word;
        for(unsigned d=0;d<depth;++d) {
            const unsigned op=digits%alphabet;digits/=alphabet;
            if(op<3) {
                const auto i=op;
                const bool accepted=p[i]==Phase::pending;
                auto lease=f.try_claim(tickets[i]);
                require(lease.valid()==accepted);
                if(accepted) { leases[i]=std::move(lease);p[i]=Phase::running;++c.claims; }
                else ++c.denials;
            } else if(op<6) {
                const auto i=op-3;
                const bool accepted=p[i]==Phase::pending;
                require(tickets[i].close()==accepted);
                if(accepted){p[i]=Phase::cancelled;++c.cancellations;}else ++c.denials;
            } else if(op<9) {
                const auto i=op-6;
                const bool accepted=p[i]==Phase::running;
                require(leases[i].close()==accepted);
                if(accepted){p[i]=Phase::retired;++c.releases;}else ++c.denials;
            } else if(op==9) {
                require(f.close()==!closed);
                if(!closed){closed=true;cancel_pending();++c.closes;}else ++c.denials;
            } else {
                using S=Fence::AdvanceStatus;
                const auto expected=closed?S::closed:count(Phase::running)?S::execution_retained:S::advanced;
                require(f.try_advance(gen)==expected);
                if(expected==S::advanced){++gen;cancel_pending();++c.advances;}
                else {++c.denials;if(expected==S::execution_retained)++c.blocked_advances;}
            }
            ++c.steps;verify();
        }
        // Physical retirement after terminal close must preserve each live lease
        // until its explicit release. All pending tickets have been revoked.
        (void)f.close();closed=true;cancel_pending();verify();
        for(unsigned i=0;i<3;++i){
            const bool active=p[i]==Phase::running;
            require(leases[i].close()==active);
            if(active)p[i]=Phase::retired;
            verify();
        }
        require(f.retirement_ready());
        ++c.histories;
    }
    require(c.histories==words && c.steps==words*depth);
    require(c.claims&&c.cancellations&&c.releases&&c.advances&&c.blocked_advances&&c.closes&&c.denials&&c.retained_closed);
    std::cout<<"NATIVE_COMPLETION_PRODUCT_PASS histories="<<c.histories<<" steps="<<c.steps
        <<" claims="<<c.claims<<" cancellations="<<c.cancellations<<" releases="<<c.releases
        <<" advances="<<c.advances<<" blocked_advances="<<c.blocked_advances<<" closes="<<c.closes
        <<" denials="<<c.denials<<" retained_closed="<<c.retained_closed<<'\n';
}
