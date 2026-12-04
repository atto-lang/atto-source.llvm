#include "oreslang/frontend/SourceIdentityRegistryV1.h"
#include <array>
#include <iostream>
#include <limits>
#include <type_traits>
using namespace atto::source_identity;
using D = Domain;
static void require(bool ok) { if (!ok) throw std::runtime_error("registry model disagreement"); }
static const std::string pkg="pkg", routine="routine";
static const Bytes pa=encode(D::TraceLabel,pkg,{routine,std::string("a")});
static const Bytes pb=encode(D::Named,pkg,{std::string("b")});
static const Bytes pc=encode(D::Named,pkg,{std::string("c")});
static const Bytes pd=encode(D::Named,pkg,{std::string("d")});
static Digest synthetic(const Bytes& value) {
    Digest d{};
    if(value==pa) d[0]=1;
    else if(value==pb || value==pc) d[0]=2;
    else if(value==pd) d[0]=3;
    else throw std::runtime_error("unexpected fixture preimage");
    return d;
}
static Uuid apply(RegistryV1& r, unsigned op) {
    switch(op) {
        case 0: return r.admit(D::TraceLabel,pkg,"site1",{routine,std::string("a")});
        case 1: return r.admit(D::TraceLabel,pkg,"site2",{routine,std::string("a")});
        case 2: return r.admit(D::Named,pkg,std::nullopt,{std::string("b")});
        case 3: return r.admit(D::Named,pkg,std::nullopt,{std::string("c")});
        case 4: return r.admit(D::Named,pkg,std::nullopt,{std::string("d")});
        case 5: return r.admit(D::TraceLabel,pkg,std::nullopt,{routine,std::string("a")});
    }
    throw std::runtime_error("bad operation");
}
template<class F> static void reject(RegistryV1& r,F fn) {
    const auto size=r.size(), bytes=r.retainedPayloadBytes();
    try { fn(); } catch(const std::invalid_argument&) {
        require(size==r.size() && bytes==r.retainedPayloadBytes()); return;
    }
    throw std::runtime_error("unexpected admission");
}
int main() {
    static_assert(!std::is_move_constructible_v<RegistryV1>);
    const std::array<unsigned,6> ids{1,1,2,2,3,0};
    unsigned admitted=0,rejected=0;
    for(unsigned h=0;h<7776;++h) {
        RegistryV1 r(2,4096,synthetic);
        std::array<int,4> model{-1,-1,-1,-1};
        const std::array<std::size_t,6> costs{pa.size()+5,pa.size()+5,pb.size(),pc.size(),pd.size(),0};
        std::size_t count=0,modelBytes=0;
        unsigned remaining=h;
        for(unsigned step=0;step<5;++step) {
            const unsigned op=remaining%6,id=ids[op]; remaining/=6;
            const bool replay=id!=0 && model[id]==static_cast<int>(op);
            const bool allowed=id!=0 && (replay || (model[id]==-1 && count<2));
            try {
                const auto actual=apply(r,op);
                require(allowed && actual[0]==id);
                if(!replay) { model[id]=static_cast<int>(op); ++count; modelBytes+=costs[op]; }
                ++admitted;
            } catch(const std::invalid_argument&) { require(!allowed); ++rejected; }
            require(r.size()==count && r.retainedPayloadBytes()==modelBytes);
        }
    }
    require(admitted==22592 && rejected==16288);
    RegistryV1 exact(1,pa.size()+5,synthetic);
    require(apply(exact,0)==apply(exact,0));
    require(exact.retainedPayloadBytes()==pa.size()+5);
    reject(exact,[&]{(void)apply(exact,1);});
    reject(exact,[&]{(void)apply(exact,2);});
    RegistryV1 shortBudget(2,pa.size()+4,synthetic);
    reject(shortBudget,[&]{(void)apply(shortBudget,0);});
    reject(shortBudget,[&]{(void)shortBudget.admit(D::Named,pkg,"site1",{std::string("b")});});
    reject(shortBudget,[&]{(void)shortBudget.admit(D::TraceLabel,pkg,"",{routine,std::string("a")});});
    reject(shortBudget,[&]{(void)shortBudget.admit(D::TraceLabel,pkg,"\xed\xa0\x80",{routine,std::string("a")});});
    RegistryV1 wide(2,std::numeric_limits<std::size_t>::max(),synthetic);
    (void)apply(wide,2);
    reject(wide,[&]{(void)apply(wide,3);});
    require(wide.retainedPayloadBytes()==pb.size());
    std::cout<<"7776 histories, 38880 transitions: "<<admitted<<" admitted, "<<rejected<<" rejected; exact byte accounting, 7 rejection controls, cap boundary passed\n";
}
