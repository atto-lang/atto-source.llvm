#include "NativePubSubSlotLedger.hpp"
#include <iostream>
#include <thread>
using L=oreslang::runtime::detail::NativePubSubSlotLedger;
static void check(bool x){if(!x)throw std::logic_error("revision invariant");}
static void usage(L& l,std::size_t s,std::size_t b){auto u=l.usage();check(u.slots==s&&u.bytes==b);}
int main(){
    for(int i=0;i<256;++i){
        L l(2,2,4,4); auto a=L::make_owner();
        auto x=l.reserve(a,1,1,1),y=l.reserve(a,2,1,1);
        L::ByteChange stale{x,0,1,0}, up{x,0,2,0},down{x,2,0,1};
        check(l.try_replace_bytes(a,&up,1));check(l.try_replace_bytes(a,&down,1));usage(l,2,0);
        check(!l.try_replace_bytes(a,&stale,1));usage(l,2,0);
        L::ByteChange mix[]={{x,0,2,2},{y,0,1,1}};
        check(!l.try_replace_bytes(a,mix,2));usage(l,2,0);
        L::ByteChange p{x,0,0,2},q{x,0,0,2};bool first=false,second=false;
        std::thread t([&]{first=l.try_replace_bytes(a,&p,1);}),u([&]{second=l.try_replace_bytes(a,&q,1);});t.join();u.join();
        check(first!=second);usage(l,2,0);
        L::ByteChange final{x,0,1,3};check(l.try_replace_bytes(a,&final,1));usage(l,2,1);
        L::ByteChange exhausted[]={{x,1,0,4},{y,0,1,0}};
        check(!l.try_replace_bytes(a,exhausted,2));usage(l,2,1);
        check(l.release(a,x));usage(l,1,0);
        L::ByteChange fresh{y,0,2,0};check(l.try_replace_bytes(a,&fresh,1));usage(l,1,2);
        check(l.release(a,y));usage(l,0,0);
    }
    std::cout<<"VERSION_PASS aba_rejections=256 mixed_batch_rejections=256 same_value_races=256 exhaustion_rejections=256 retirement_after_exhaustion=256\n";
}
