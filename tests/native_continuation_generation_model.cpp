// Actual production fence versus independent bounded sequential model.
// Capacity one, two retained ticket identities, five-operation words.
// No claim of exhaustive concurrency, scheduler integration or full-width identity exploration.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>

using Fence=oreslang::runtime::NativeSelectContinuationFence<1>;
using Admission=Fence::AdmissionStatus;
using Advance=Fence::AdvanceStatus;
constexpr auto maximum=std::numeric_limits<std::uint64_t>::max();
constexpr unsigned alphabet=11, depth=5, words=161051;
void require(bool b,const char* why){if(!b)throw std::runtime_error(why);}
struct Model {
    std::uint64_t generation;
    bool closed=false;
    std::array<bool,2> issued{},pending{},held{};
    unsigned count(const std::array<bool,2>& a)const{return unsigned(a[0])+unsigned(a[1]);}
    Admission admit(unsigned i){
        if(closed)return Admission::closed;
        if(count(pending)+count(held)==1)return Admission::capacity_exhausted;
        issued[i]=pending[i]=true;return Admission::accepted;
    }
    bool claim(unsigned i){if(!pending[i])return false;pending[i]=false;held[i]=true;return true;}
    bool cancel(unsigned i){if(!pending[i])return false;pending[i]=false;return true;}
    bool release(unsigned i){if(!held[i])return false;held[i]=false;return true;}
    Advance advance(std::uint64_t expected){
        if(closed)return Advance::closed;
        if(expected!=generation)return Advance::stale_generation;
        if(count(held))return Advance::execution_retained;
        if(generation==maximum)return Advance::generation_exhausted;
        ++generation;pending={};return Advance::advanced;
    }
    bool close(){if(closed)return false;closed=true;pending={};return true;}
};
void compare(Fence& f,const Model& m,const std::array<Fence::Ticket,2>& tickets,
             const std::array<Fence::Execution,2>& leases){
    require(f.generation()==m.generation&&f.closed()==m.closed,"generation/close");
    require(f.pending_tickets()==m.count(m.pending)&&f.executing()==m.count(m.held),"physical counts");
    require(f.pending_tickets()+f.executing()<=1,"capacity");
    require(f.retirement_ready()==(m.closed&&!m.count(m.pending)&&!m.count(m.held)),"retirement");
    for(unsigned i=0;i<2;++i){
        require(tickets[i].active()==m.pending[i],"ticket identity");
        require(leases[i].valid()==m.held[i],"lease identity");
    }
}
void exhaustive(std::uint64_t initial){
    unsigned transitions=0, reused=0, stale=0, exhausted=0, retained=0;
    for(unsigned code=0;code<words;++code){
        unsigned digits=code;Fence f(initial);Model m{initial};
        std::array<Fence::Ticket,2> t{};std::array<Fence::Execution,2> e{};
        compare(f,m,t,e);
        for(unsigned j=0;j<depth;++j){
            unsigned op=digits%alphabet;digits/=alphabet;
            if(op<2){
                // Preserve each identity after successful admission, even after
                // cancellation/claim. Repeated issuance into that handle is outside this model.
                if(!m.issued[op]){
                    const bool prior=m.issued[1-op];
                    auto expected=m.admit(op);auto got=f.try_register_continuation(m.generation);
                    require(got.status==expected,"admission");
                    if(expected==Admission::accepted){t[op]=std::move(got.ticket);reused+=unsigned(prior);}
                    else require(!got.ticket.active(),"denied admission returned active ticket");
                }
            }else if(op<4){
                unsigned i=op-2;const bool was_stale=m.issued[i]&&!m.pending[i];
                bool expected=m.claim(i);auto got=f.try_claim(t[i]);
                require(got.valid()==expected,"claim");
                if(expected)e[i]=std::move(got);
                stale+=unsigned(was_stale&&!expected);
            }else if(op<6){unsigned i=op-4;require(t[i].close()==m.cancel(i),"cancel");}
            else if(op<8){unsigned i=op-6;require(e[i].close()==m.release(i),"release");}
            else if(op<10){
                const auto expected_generation=op==8?m.generation:m.generation-1;
                auto expected=m.advance(expected_generation);
                require(f.try_advance(expected_generation)==expected,"advance");
                exhausted+=unsigned(expected==Advance::generation_exhausted);
                retained+=unsigned(expected==Advance::execution_retained);
            }else require(f.close()==m.close(),"close");
            ++transitions;compare(f,m,t,e);
        }
    }
    require(transitions==words*depth&&reused&&stale&&retained,"coverage absent");
    require((initial==maximum-1)==(exhausted>0),"generation boundary absent");
    std::cout<<"GENERATION_MODEL_PASS initial="<<(initial==1?"one":"near_max")
             <<" words="<<words<<" transitions="<<transitions<<" reused="<<reused
             <<" stale_claims="<<stale<<" exhausted="<<exhausted<<" retained="<<retained<<'\n';
}
void directed(){
    Fence f,peer;
    auto old=f.register_continuation(1);
    require(!peer.try_claim(old).valid(),"foreign ticket admitted");
    require(old.close(),"cancel");
    auto current=f.register_continuation(1);
    require(!old.close()&&!f.try_claim(old).valid()&&current.active(),"same-generation reuse");
    require(f.advance(1)&&!current.active(),"generation advance");
    auto next=f.register_continuation(2);
    require(!current.close()&&!f.try_claim(current).valid()&&next.active(),"cross-generation reuse");
    auto lease=f.try_claim(next);require(lease.valid(),"claim");
    auto moved=std::move(lease);
    require(!lease.valid()&&!lease.close()&&moved.valid(),"move identity");
    require(f.try_advance(2)==Advance::execution_retained,"advance retained");
    require(f.close()&&!f.retirement_ready(),"premature retirement");
    require(moved.close()&&!moved.close()&&f.retirement_ready(),"one-shot release");
    Fence boundary(maximum);
    auto last=boundary.register_continuation(maximum);
    require(boundary.try_advance(maximum)==Advance::generation_exhausted&&last.active(),"exhaustion changed state");
    require(boundary.try_register_continuation(maximum-1).status==Admission::stale_generation,"stale registration");
    require(boundary.close()&&boundary.retirement_ready(),"boundary close");
    std::cout<<"GENERATION_DIRECTED_PASS cases=3\n";
}
int main(){try{exhaustive(1);exhaustive(maximum-1);directed();}
catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
