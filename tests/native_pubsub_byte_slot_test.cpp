#include "NativePubSubSlotLedger.hpp"
#include <iostream>
#include <thread>
using L=oreslang::runtime::detail::NativePubSubSlotLedger;
static void check(bool x){if(!x)throw std::logic_error("byte/slot invariant");}
static void usage(L& l,std::size_t s,std::size_t b){auto u=l.usage();check(u.slots==s&&u.bytes==b);}
int main(){
    for(int i=0;i<256;++i){
        L l(3,3,6), foreign(3,3,6);
        auto a=L::make_owner(), b=L::make_owner();
        auto x=l.reserve(a,1,1,1), y=l.reserve(a,2,1,1), z=l.reserve(b,1,1,1), f=foreign.reserve(a,1,1,1);
        L::ByteChange charge[]={{y,0,2,0},{x,0,2,0}};
        check(l.try_replace_bytes(a,charge,2));usage(l,3,4);
        L::ByteChange own{z,0,2,0};check(l.try_replace_bytes(b,&own,1));usage(l,3,6);
        L::ByteChange over[]={{x,2,1,1},{y,2,4,1}};check(!l.try_replace_bytes(a,over,2));usage(l,3,6);
        L::ByteChange dup[]={{x,2,1,1},{x,2,1,1}};check(!l.try_replace_bytes(a,dup,2));usage(l,3,6);
        L::ByteChange mixed[]={{x,2,1,1},{z,2,1,1}};check(!l.try_replace_bytes(a,mixed,2));usage(l,3,6);
        L::ByteChange wrong[]={{x,2,1,1},{f,0,1,0}};check(!l.try_replace_bytes(a,wrong,2));usage(l,3,6);
        L::ByteChange stale[]={{x,1,0,1},{y,2,0,1}};check(!l.try_replace_bytes(a,stale,2));usage(l,3,6);
        L::ByteChange swap[]={{x,2,4,1},{y,2,0,1}};check(l.try_replace_bytes(a,swap,2));usage(l,3,6);
        bool first=false,second=false;
        std::thread t([&]{first=l.release(a,x);}), u([&]{second=l.release(a,x);});t.join();u.join();
        check(first!=second);usage(l,2,2);
        L::ByteChange replay{x,4,0,2};check(!l.try_replace_bytes(a,&replay,1));usage(l,2,2);
        check(!l.release(b,y));usage(l,2,2);
        auto replacement=l.reserve(a,1,1,1);usage(l,3,2);
        L::ByteChange one{replacement,0,4,0}, two{replacement,0,3,0};
        bool p=false,q=false;
        std::thread v([&]{p=l.try_replace_bytes(a,&one,1);}),w([&]{q=l.try_replace_bytes(a,&two,1);});v.join();w.join();
        check(p!=q);usage(l,3,p?6:5);
        check(l.release(a,replacement));usage(l,2,2);
        check(l.release(a,y));usage(l,1,2);
        check(l.release(b,z));usage(l,0,0);
        check(foreign.release(a,f));
    }
    L l(2,2,6);auto a=L::make_owner();auto x=l.reserve(a,1,1,1);
    L::ByteChange huge{x,0,static_cast<std::size_t>(-1),0};
    check(!l.try_replace_bytes(a,&huge,1));usage(l,1,0);check(l.release(a,x));
    std::cout<<"BYTE_SLOT_PASS cycles=256 release_races=256 replacement_races=256 rejected_batches=1536 overflow_control=1\n";
}
