#include "pending_index.hpp"
#include <cassert>
#include <iostream>

// Compare actual index with an independent circular linear scan.
template<unsigned A> void exercise(){
    PendingIndex<A> p;std::array<bool,A> oracle{};unsigned cursor=0;
    auto choose=[&]()->std::optional<unsigned>{
        for(unsigned off=0;off<A;++off){const unsigned j=(cursor+off)%A;if(oracle[j])return j;}
        return std::nullopt;
    };
    auto check=[&]{assert(p.invariant()&&p.candidate()==choose());};
    // Dense membership and wrap across every slot, including partial final words.
    assert(!p.insert(A)&&!p.remove(A)&&!p.commit(A));
    for(unsigned id=0;id<A;++id){assert(p.insert(id)&&!p.insert(id));oracle[id]=true;}
    for(unsigned id=0;id<A;++id){check();assert(p.commit(id));oracle[id]=false;cursor=(id+1)%A;}
    check();assert(!p.candidate());
    uint32_t seed=0x12345678;
    for(unsigned i=0;i<20000;++i){
        seed^=seed<<13;seed^=seed>>17;seed^=seed<<5;
        const unsigned id=seed%A;
        switch((seed>>16)%4){
        case 0: assert(p.insert(id)==!oracle[id]);oracle[id]=true;break;
        case 1: assert(p.remove(id)==oracle[id]);oracle[id]=false;break;
        case 2: {const auto expected=choose();assert(p.candidate()==expected);if(expected){assert(p.commit(*expected));oracle[*expected]=false;cursor=(*expected+1)%A;}break;}
        case 3: if(choose()!=std::optional<unsigned>{id})assert(!p.commit(id));break;
        }
        check();
    }
    PendingIndex<A> expected;
    for(unsigned id=0;id<A;++id)if(oracle[id])assert(expected.insert(id));
    assert(p.membership_matches(expected));
    if(oracle[0])assert(expected.remove(0));else assert(expected.insert(0));
    assert(!p.membership_matches(expected));
}
int main(){
    exercise<1>();exercise<8>();exercise<63>();exercise<64>();exercise<65>();exercise<127>();exercise<128>();exercise<129>();exercise<2048>();exercise<4096>();
    std::cout<<"PENDING_HIERARCHY_PASS sizes=10 random_ops=200000 dense_slots=6729\n";
}
