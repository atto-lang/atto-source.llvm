// Trusted-host only; no compiler lowering or Box admission claim.
#include "oreslang/runtime/NativeAtomicScalarV1.hpp"
#include <array>
#include <barrier>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <thread>
#include <vector>
#include <bit>
#include <algorithm>
using namespace oreslang::runtime::native_ownership_v1;
using I=std::int64_t;
using U=std::uint64_t;
using S=AtomicStatus;
using O=Ordering;
constexpr I lo=std::numeric_limits<I>::min(),hi=std::numeric_limits<I>::max(),sentinel=17;
static void require(bool ok,const char* why){if(!ok){std::cerr<<why<<'\n';std::abort();}}
static I load(const AtomicScalar<I>& c){I value=0;require(c.load(&value)==S::Ok,"load");return value;}
static void wide(){
    constexpr std::array<I,11> values{lo,lo+1,lo/2,-2,-1,0,1,2,hi/2,hi-1,hi};
    unsigned cases=0;
    for(I a:values)for(I b:values)for(int order=-1;order<=5;++order)for(bool sub:{false,true}){
        AtomicScalar<I> c(a);I previous=sentinel;
        U x=std::bit_cast<U>(a),y=std::bit_cast<U>(b),z=sub?x-y:x+y;
        bool sx=x>>63,sy=y>>63,sz=z>>63;
        bool overflow=(sub?sx!=sy:sx==sy)&&sx!=sz;
        auto expected=order<0||order>4?S::InvalidOrder:overflow?S::Overflow:S::Ok;
        auto actual=sub?c.fetch_sub(b,&previous,static_cast<O>(order)):c.fetch_add(b,&previous,static_cast<O>(order));
        require(actual==expected,"arithmetic status");require(previous==(expected==S::Ok?a:sentinel),"receipt mutation");
        require(load(c)==(expected==S::Ok?std::bit_cast<I>(z):a),"arithmetic final state");++cases;
    }
    require(cases==1694,"case census");std::cout<<"LLVM_ATOMIC_WIDE_PASS cases="<<cases<<'\n';
}
static void orders(){
    constexpr std::array<unsigned,5> mask{1,3,1,3,19};
    for(int s=-1;s<=5;++s)for(int f=-1;f<=5;++f){
        AtomicScalar<I> c(42);I expected=41;
        bool valid=s>=0&&s<=4&&f>=0&&f<=4&&((mask[static_cast<unsigned>(s)]>>static_cast<unsigned>(f))&1U);
        auto result=c.compare_exchange(&expected,7,static_cast<O>(s),static_cast<O>(f));
        require(result==(valid?S::Mismatch:S::InvalidOrder),"CAS reject status");
        require(expected==(valid?42:41)&&load(c)==42,"CAS reject output/state");
        if(valid){require(c.compare_exchange(&expected,7,static_cast<O>(s),static_cast<O>(f))==S::Ok&&expected==42&&load(c)==7,"CAS success");}
    }
    AtomicScalar<I> c(6);I out=sentinel;
    require(c.fetch_and(3,&out)==S::Ok&&out==6,"and");require(c.fetch_or(4,&out)==S::Ok&&out==2,"or");
    require(c.fetch_xor(3,&out)==S::Ok&&out==6,"xor");require(c.swap(42,&out)==S::Ok&&out==5,"swap");
    require(c.store(9)==S::Ok&&load(c)==9,"store");
    require(c.fetch_add(1,nullptr)==S::InvalidOutput&&c.fetch_sub(1,nullptr)==S::InvalidOutput&&load(c)==9,"null output");
    for(int n=-1;n<=5;++n){auto o=static_cast<O>(n);auto expect=n==1||n==3?std::memory_order_acquire:n==4?std::memory_order_seq_cst:std::memory_order_relaxed;require(arithmetic_observation_order(o)==expect,"observation order");}
    std::cout<<"LLVM_ATOMIC_ORDERS_PASS cas_pairs=49 observation_orders=7\n";
}
static void race(bool sub){
    constexpr unsigned cap=4096,workers=4,attempts=2048;I start=sub?lo+cap:hi-cap,limit=sub?lo:hi;
    AtomicScalar<I> c(start);std::barrier gate(workers);std::array<std::vector<I>,workers> receipts;
    std::array<unsigned,workers> overflow{};std::array<std::thread,workers> threads;
    for(unsigned id=0;id<workers;++id)threads[id]=std::thread([&,id]{gate.arrive_and_wait();for(unsigned n=0;n<attempts;++n){I out=sentinel;auto o=static_cast<O>((id+n)%5);auto s=sub?c.fetch_sub(1,&out,o):c.fetch_add(1,&out,o);if(s==S::Ok)receipts[id].push_back(out);else{require(s==S::Overflow&&out==sentinel,"race reject");++overflow[id];}}});
    for(auto& t:threads)t.join();
    std::vector<I> got;unsigned rejected=0;for(unsigned id=0;id<workers;++id){got.insert(got.end(),receipts[id].begin(),receipts[id].end());rejected+=overflow[id];}
    std::sort(got.begin(),got.end());require(got.size()==cap&&rejected==cap&&load(c)==limit,"race census");
    for(unsigned i=0;i<cap;++i)require(got[i]==(sub?lo+1+i:start+i),"unique receipt");
    std::cout<<"LLVM_ATOMIC_RACE_PASS "<<(sub?"sub":"add")<<" successes="<<got.size()<<" overflow="<<rejected<<'\n';
}
int main(){wide();orders();race(false);race(true);}
