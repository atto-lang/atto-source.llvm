#include "OwnerCompletionPump.hpp"
#include <array>
#include <cstdlib>
#include <iostream>
#include <optional>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
static void check(bool ok){if(!ok)std::abort();}
using P=OwnerCompletionPump<2>;
static std::size_t rank(P& p){
    auto s=p.resource_snapshot();
    check(s.sealed && s.capacity==s.free+s.reserved+s.ready+s.running+s.retired && s.running<=1);
    const auto r=3*s.reserved+2*s.ready+s.running;
    check(s.drained==(r==0));
    return r;
}
int main(){
    std::size_t histories=0,steps=0,claims=0;
    // Two independent pumps, two accepted reservations each. Every ordering
    // of the two four-operation scripts; each role assignment and cancellation mask.
    for(unsigned roles=0;roles<2;++roles)for(unsigned cancels=0;cancels<16;++cancels)
    for(unsigned mask=0;mask<256;++mask){
        unsigned ones=0;for(unsigned k=0;k<8;++k)ones+=(mask>>k)&1u;
        if(ones!=4)continue;
        std::array<P,2> p;
        std::array<std::array<std::optional<P::Ticket>,2>,2> t;
        for(unsigned i=0;i<2;++i){
            for(auto& x:t[i]){x=p[i].reserve();check(x.has_value());}
            p[i].seal();check(rank(p[i])==6);
        }
        unsigned pos[2]={0,0},delivered[2]={0,0};
        for(unsigned k=0;k<8;++k){
            unsigned i=((mask>>k)&1u)^roles,j=1-i,op=pos[i]++;
            auto before=rank(p[i]),peer=rank(p[j]);
            check(!p[i].reserve().has_value());
            check(!p[i].complete(*t[j][0],999));check(!p[i].cancel(*t[j][0]));
            check(rank(p[i])==before&&rank(p[j])==peer);
            if(op<2){
                const bool cancel=(cancels>>(2*i+op))&1u;
                if(cancel){check(p[i].cancel(*t[i][op]));check(rank(p[i])+3==before);}
                else{check(p[i].complete(*t[i][op],10*i+op));check(rank(p[i])+1==before);}
            }else{
                unsigned expected=delivered[i];
                while(expected<2&&((cancels>>(2*i+expected))&1u))++expected;
                auto out=p[i].run_one(0ms,[&](auto v){
                    check(expected<2&&v==10*i+expected);
                    check(rank(p[i])+1==before&&rank(p[j])==peer);
                    check(!p[i].sealed_and_drained());++claims;
                    delivered[i]=expected+1;
                });
                if(expected==2){check(out==P::Result::drained&&rank(p[i])==before&&before==0);}
                else{check(out==P::Result::ran&&rank(p[i])+2==before);}
            }
            check(rank(p[j])==peer);
            ++steps;
        }
        for(unsigned i=0;i<2;++i){
            check(rank(p[i])==0&&p[i].sealed_and_drained());
            for(auto& x:t[i]){check(!p[i].cancel(*x));check(!p[i].complete(*x,999));}
        }
        ++histories;
    }
    check(histories==2240&&steps==17920&&claims==4480);
    std::cout<<"OWNER_COMPOSED_DRAIN_PASS histories="<<histories<<" steps="<<steps<<" claims="<<claims<<" guest=no\n";
}
