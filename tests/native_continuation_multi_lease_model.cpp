// Capacity-two, three preserved ticket identities; exhaustive four-operation suffixes.
// Independent finite specification; no exhaustive concurrent or scheduler claim.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
using F=oreslang::runtime::NativeSelectContinuationFence<2>;
using A=F::AdmissionStatus;
using V=F::AdvanceStatus;
constexpr auto max=std::numeric_limits<std::uint64_t>::max();
void need(bool v,const char* why){if(!v)throw std::runtime_error(why);}
enum class S { unused,pending,held,settled };
struct Model{
    std::uint64_t gen;
    bool closed=false;
    std::array<S,3> s{};
    unsigned count(S x)const{unsigned n=0;for(auto y:s)n+=unsigned(x==y);return n;}
    A admit(unsigned i){
        if(closed)return A::closed;
        if(count(S::pending)+count(S::held)>=2)return A::capacity_exhausted;
        s[i]=S::pending;return A::accepted;
    }
    bool change(unsigned i,S from,S to){if(s[i]!=from)return false;s[i]=to;return true;}
    void cancel_pending(){for(auto& x:s)if(x==S::pending)x=S::settled;}
    V advance(std::uint64_t wanted){
        if(closed)return V::closed;
        if(wanted!=gen)return V::stale_generation;
        if(count(S::held))return V::execution_retained;
        if(gen==max)return V::generation_exhausted;
        ++gen;cancel_pending();return V::advanced;
    }
    bool close(){if(closed)return false;closed=true;cancel_pending();return true;}
};
using Tickets=std::array<F::Ticket,3>;
using Leases=std::array<F::Execution,3>;
void check(F& f,const Model& m,const Tickets& t,const Leases& e){
    need(f.generation()==m.gen&&f.closed()==m.closed,"generation/close");
    need(f.pending_tickets()==m.count(S::pending)&&f.executing()==m.count(S::held),"physical counts");
    need(f.pending_tickets()+f.executing()<=2,"capacity");
    need(f.retirement_ready()==(m.closed&&m.count(S::held)==0&&m.count(S::pending)==0),"retirement");
    for(unsigned i=0;i<3;++i){
        need(t[i].active()==(m.s[i]==S::pending),"ticket identity");
        need(e[i].valid()==(m.s[i]==S::held),"lease identity");
        if(e[i].valid())need(e[i].generation()==m.gen,"lease generation");
    }
}
void run(std::uint64_t initial,unsigned profile){
    unsigned steps=0,calls=0,two=0,partial=0,third=0,stale=0,exhaust=0;
    for(unsigned code=0;code<50625;++code){
        F f(initial);Model m{initial};Tickets t{};Leases e{};
        if(profile){
            for(unsigned i=0;i<2;++i){
                need(m.admit(i)==A::accepted,"model setup");
                t[i]=f.register_continuation(initial);
                if(i==0||profile==2){
                    need(m.change(i,S::pending,S::held),"model claim setup");
                    e[i]=f.try_claim(t[i]);need(e[i].valid(),"claim setup");
                }
            }
        }
        check(f,m,t,e);
        unsigned digits=code;
        for(unsigned j=0;j<4;++j){
            const unsigned op=digits%15,i=op%3;digits/=15;
            if(op<3){
                if(m.s[i]==S::unused){
                    ++calls;const bool is_third=i==2&&m.s[0]!=S::unused&&m.s[1]!=S::unused;
                    auto expected=m.admit(i);auto actual=f.try_register_continuation(m.gen);
                    need(actual.status==expected,"admission");
                    if(expected==A::accepted){t[i]=std::move(actual.ticket);third+=unsigned(is_third);}
                    else need(!actual.ticket.active(),"denied ticket active");
                }
            }else if(op<6){
                ++calls;const bool old=m.s[i]!=S::unused;
                const bool expected=m.change(i,S::pending,S::held);
                auto actual=f.try_claim(t[i]);need(actual.valid()==expected,"claim");
                if(expected)e[i]=std::move(actual);else stale+=unsigned(old);
            }else if(op<9){++calls;need(t[i].close()==m.change(i,S::pending,S::settled),"cancel");}
            else if(op<12){
                ++calls;const bool both=m.count(S::held)==2;
                const bool expected=m.change(i,S::held,S::settled);
                need(e[i].close()==expected,"release");partial+=unsigned(both&&expected);
            }else if(op<14){
                ++calls;const auto wanted=op==12?m.gen:m.gen-1;
                const auto expected=m.advance(wanted);
                need(f.try_advance(wanted)==expected,"advance");exhaust+=unsigned(expected==V::generation_exhausted);
            }else{++calls;need(f.close()==m.close(),"close");}
            ++steps;two+=unsigned(m.count(S::held)==2);check(f,m,t,e);
        }
        f.close();for(auto& lease:e)lease.close();need(f.retirement_ready(),"conditional retirement");
    }
    std::cout<<"MULTI_LEASE_PASS initial="<<(initial==1?"one":"near_max")<<" profile="<<profile
        <<" words=50625 steps="<<steps<<" calls="<<calls<<" two_held="<<two
        <<" partial_release="<<partial<<" third_admission="<<third<<" stale_claims="<<stale
        <<" exhausted="<<exhaust<<'\n';
}
int main(){try{for(auto initial:{std::uint64_t{1},max-1})for(unsigned p=0;p<3;++p)run(initial,p);}
catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
