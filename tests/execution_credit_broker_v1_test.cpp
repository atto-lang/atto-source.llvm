#include "ExecutionCreditBrokerV1.hpp"
#include <atomic>
#include <iostream>
#include <thread>
using namespace atto::host;
using B = ExecutionCreditBrokerV1<>;
using S = CreditStatus;
using L = CreditLane;
static void need(bool value) { if (!value) throw std::runtime_error("execution credit invariant"); }
static constexpr std::array<L,4> lanes{L::Shared,L::Private,L::Untrusted,L::Control};
template<class F> S retry(F f) {
    for (unsigned n=0;n<100000;++n) {
        auto s=f(); if(s!=S::Busy) return s; std::this_thread::yield();
    }
    throw std::runtime_error("contention did not settle");
}
static void admission_table() {
    unsigned cases=0;
    for(unsigned cap=1;cap<=4;++cap) for(unsigned mask=0;mask<16;++mask) {
        unsigned used=0;for(unsigned i=0;i<4;++i)used+=(mask>>i)&1;
        if(used>cap)continue;
        for(bool pending:{false,true})for(unsigned i=0;i<4;++i){
            B b(cap);
            for(unsigned j=0;j<4;++j)if(mask&(1u<<j))need(b.try_acquire(lanes[j]).status==S::Ok);
            need(b.set_control_pending(pending)==S::Ok);
            auto got=b.try_acquire(lanes[i]);
            bool allow=!(mask&(1u<<i))&&used<cap&&(!pending||i==3||used+1<cap);
            need((got.status==S::Ok)==allow);need(got.lease.has_value()==allow);
            need(b.snapshot()->used==used+static_cast<unsigned>(allow));++cases;
        }
    }
    need(cases==376);
}
static void identities() {
    for(unsigned c:{0u,5u}) {bool threw=false;try { B b(c); }catch(const std::invalid_argument&){threw=true;}need(threw);}
    B a(1),b(1);
    need(a.try_acquire(static_cast<L>(99)).status==S::Denied);
    auto old=a.try_acquire(L::Shared).lease.value(), foreign=b.try_acquire(L::Shared).lease.value();
    need(a.cancel(foreign)==S::Denied);need(a.retire(foreign,true)==S::Denied);
    need(a.cancel(old)==S::Ok);need(a.cancel(old)==S::Denied);need(a.retire(old,false)==S::Denied);
    need(a.snapshot()->used==1);need(a.set_control_pending(true)==S::Ok);
    need(a.try_acquire(L::Control).status==S::Denied);need(a.retire(old,true)==S::Ok);
    need(a.retire(old,true)==S::Denied);need(a.try_acquire(L::Private).status==S::Denied);
    auto control=a.try_acquire(L::Control).lease.value();need(a.retire(control,true)==S::Ok);
    need(a.set_control_pending(false)==S::Ok);
    auto current=a.try_acquire(L::Shared).lease.value();need(a.retire(old,true)==S::Denied);
    need(a.snapshot()->used==1);need(a.retire(current,true)==S::Ok);need(b.retire(foreign,true)==S::Ok);
    ExecutionCreditBrokerV1<2> limited(1);
    for(unsigned i=1;i<=2;++i){auto l=limited.try_acquire(L::Shared).lease.value();need(l.epoch()==i);need(limited.retire(l,true)==S::Ok);}
    need(limited.try_acquire(L::Shared).status==S::Denied);need(limited.snapshot()->used==0);
}
static void retire_races(){
    for(unsigned round=0;round<128;++round){
        B b(2);auto lease=b.try_acquire(L::Shared).lease.value(),peer=b.try_acquire(L::Private).lease.value();
        std::atomic<unsigned> arrived{0};std::array<S,3> results{};
        auto start=[&]{arrived.fetch_add(1);while(arrived.load()!=3)std::this_thread::yield();};
        std::thread t1([&]{start();results[0]=retry([&]{return b.retire(lease,true);});});
        std::thread t2([&]{start();results[1]=retry([&]{return b.retire(lease,true);});});
        std::thread t3([&]{start();results[2]=retry([&]{return b.cancel(lease);});});
        t1.join();t2.join();t3.join();
        need((results[0]==S::Ok&&results[1]==S::Denied)||(results[1]==S::Ok&&results[0]==S::Denied));
        need(results[2]==S::Ok||results[2]==S::Denied);need(b.snapshot()->used==1);
        need(b.retire(lease,true)==S::Denied);need(b.retire(peer,true)==S::Ok);need(b.snapshot()->used==0);
    }
}
static void admission_races(){
    for(unsigned cap=1;cap<=4;++cap)for(unsigned round=0;round<32;++round){
        B b(cap);std::atomic<unsigned> arrived{0};
        std::array<B::Admission,4> results{};std::array<std::thread,4> threads;
        for(unsigned i=0;i<4;++i)threads[i]=std::thread([&,i]{
            arrived.fetch_add(1);while(arrived.load()!=4)std::this_thread::yield();
            auto s=retry([&]{
                auto r=b.try_acquire(lanes[i]);auto status=r.status;
                results[i].status=status;
                if(r.lease)results[i].lease.emplace(*r.lease);
                return status;
            });need(s==S::Ok||s==S::Denied);
        });
        for(auto& t:threads)t.join();
        unsigned admitted=0;
        for(auto& r:results)if(r.lease){++admitted;need(r.status==S::Ok);}
        need(admitted==cap);need(b.snapshot()->used==cap);
        for(auto& r:results)if(r.lease)need(b.retire(*r.lease,true)==S::Ok);
        need(b.snapshot()->used==0);
    }
}
int main(){admission_table();identities();retire_races();admission_races();std::cout<<"NATIVE_CREDIT_PASS cases=376 retirement_races=128 admission_races=128\n";}
