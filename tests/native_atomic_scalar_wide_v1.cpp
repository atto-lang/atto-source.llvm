#include "oreslang/runtime/NativeAtomicScalarV1.hpp"
#include <array>
#include <bit>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <thread>
#include <barrier>
#include <vector>
#include <algorithm>
using namespace oreslang::runtime::native_ownership_v1;
using I=std::int64_t;using U=std::uint64_t;
constexpr I lo=std::numeric_limits<I>::min(),hi=std::numeric_limits<I>::max();
static void require(bool b,const char* why){if(!b){std::cerr<<why<<'\n';std::abort();}}
static void wide(){
    const std::array<I,11> values{lo,lo+1,lo/2,-2,-1,0,1,2,hi/2,hi-1,hi};
    unsigned count=0;
    for(I a:values)for(I b:values)for(int o=-1;o<=5;++o)for(bool sub:{false,true}){
        AtomicScalar<I> c(a);I previous=17;
        const U x=std::bit_cast<U>(a),y=std::bit_cast<U>(b),z=sub?x-y:x+y;
        const bool sx=x>>63,sy=y>>63,sz=z>>63;
        const bool overflow=(sub?sx!=sy:sx==sy)&&sx!=sz;
        const auto expected=o<0||o>4?AtomicStatus::InvalidOrder:overflow?AtomicStatus::Overflow:AtomicStatus::Ok;
        auto s=sub?c.fetch_sub(b,&previous,static_cast<Ordering>(o)):c.fetch_add(b,&previous,static_cast<Ordering>(o));
        require(s==expected,"status");require(previous==(s==AtomicStatus::Ok?a:17),"output");
        I out=0;require(c.load(&out)==AtomicStatus::Ok&&out==(s==AtomicStatus::Ok?std::bit_cast<I>(z):a),"state");++count;
    }
    require(count==1694,"count");
    std::cout<<"LLVM_ATOMIC_WIDE_ORACLE_PASS cases="<<count<<'\n';
}
static void matrix(){
    constexpr std::array<unsigned,5> masks{1,3,1,3,19};
    for(int s=-1;s<=5;++s)for(int f=-1;f<=5;++f){
        AtomicScalar<I> c(42);I expected=41,out=0;
        const bool ok=s>=0&&s<=4&&f>=0&&f<=4&&((masks[s]>>f)&1U);
        auto actual=c.compare_exchange(&expected,7,static_cast<Ordering>(s),static_cast<Ordering>(f));
        require(actual==(ok?AtomicStatus::Mismatch:AtomicStatus::InvalidOrder),"CAS mismatch");
        require(expected==(ok?42:41),"CAS receipt");
        expected=42;actual=c.compare_exchange(&expected,7,static_cast<Ordering>(s),static_cast<Ordering>(f));
        require(actual==(ok?AtomicStatus::Ok:AtomicStatus::InvalidOrder)&&expected==42,"CAS success");
        require(c.load(&out)==AtomicStatus::Ok&&out==(ok?7:42),"CAS state");
    }
    AtomicScalar<I> c(6);I old=0;
    require(c.fetch_and(3,&old)==AtomicStatus::Ok&&old==6,"and");
    require(c.fetch_or(4,&old)==AtomicStatus::Ok&&old==2,"or");
    require(c.fetch_xor(3,&old)==AtomicStatus::Ok&&old==6,"xor");
    require(c.swap(42,&old)==AtomicStatus::Ok&&old==5,"swap");
    require(c.store(9)==AtomicStatus::Ok&&c.load(&old)==AtomicStatus::Ok&&old==9,"store/load");
    require(c.fetch_add(1,nullptr)==AtomicStatus::InvalidOutput&&c.load(&old)==AtomicStatus::Ok&&old==9,"null output");
    std::cout<<"LLVM_ATOMIC_CAS_PASS pairs=49\n";
}
static void race(bool sub){
    constexpr int capacity=4096,lanes=4,attempts=2048;
    I start=sub?lo+capacity:hi-capacity;AtomicScalar<I> c(start);std::barrier gate(lanes);
    std::array<std::vector<I>,lanes> results;std::array<unsigned,lanes> errors{};
    std::array<std::thread,lanes> threads;
    for(int l=0;l<lanes;++l)threads[l]=std::thread([&,l]{
        gate.arrive_and_wait();
        for(int n=0;n<attempts;++n){
            I old=17;auto order=static_cast<Ordering>((l+n)%5);
            auto s=sub?c.fetch_sub(1,&old,order):c.fetch_add(1,&old,order);
            if(s==AtomicStatus::Ok)results[l].push_back(old);
            else {require(s==AtomicStatus::Overflow&&old==17,"overflow receipt");++errors[l];}
        }
    });
    for(auto& t:threads)t.join();
    std::vector<I> seen;unsigned rejected=0;
    for(int l=0;l<lanes;++l){seen.insert(seen.end(),results[l].begin(),results[l].end());rejected+=errors[l];}
    std::sort(seen.begin(),seen.end());require(seen.size()==capacity&&rejected==4096,"race census");
    for(int n=0;n<capacity;++n)require(seen[n]==(sub?lo+1+n:start+n),"unique receipts");
    I out=0;require(c.load(&out)==AtomicStatus::Ok&&out==(sub?lo:hi),"race final");
    std::cout<<"LLVM_ATOMIC_RACE_PASS "<<(sub?"sub":"add")<<" successes=4096 overflows=4096\n";
}
int main(){wide();matrix();race(false);race(true);}
