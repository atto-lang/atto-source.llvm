// Actual allocator-aware fence lifetime; no whole-actor allocator or zero-GC claim.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <new>
#include <thread>
using F=oreslang::runtime::NativeSelectContinuationFence<2>;
static void need(bool ok){if(!ok)std::abort();}
struct Ledger {
    std::atomic<std::size_t> allocs{0}, frees{0}, bytes{0};
    bool fail=false;
};
template<class T> struct Tracking {
    using value_type=T;
    Ledger* ledger;
    explicit Tracking(Ledger& l) noexcept:ledger(&l){}
    template<class U> Tracking(const Tracking<U>& a) noexcept:ledger(a.ledger){}
    T* allocate(std::size_t n){
        if(ledger->fail)throw std::bad_alloc();
        T* p=std::allocator<T>{}.allocate(n);
        ledger->allocs.fetch_add(1);ledger->bytes.fetch_add(n*sizeof(T));return p;
    }
    void deallocate(T* p,std::size_t n) noexcept{
        need(ledger->bytes.fetch_sub(n*sizeof(T))>=n*sizeof(T));
        ledger->frees.fetch_add(1);std::allocator<T>{}.deallocate(p,n);
    }
    template<class U> bool operator==(const Tracking<U>& a)const noexcept{return ledger==a.ledger;}
};
int main(){
    std::size_t churn=0,retired=0;
    for(unsigned round=0;round<256;++round){
        Ledger ledger;
        F::Ticket stale,copy;
        F::Execution external;
        {
            F f(std::allocator_arg,Tracking<std::byte>(ledger));
            const auto allocated=ledger.allocs.load(), bytes=ledger.bytes.load();
            need(allocated>0&&bytes>0&&ledger.frees==0);
            for(unsigned i=0;i<128;++i){
                const auto g=f.generation();
                auto t=f.register_continuation(g);
                auto running=f.try_claim(t);
                need(running.valid()&&!t.active()&&!f.advance(g));
                need(running.close()&&f.advance(g));
                need(ledger.allocs==allocated&&ledger.bytes==bytes&&ledger.frees==0);
                ++churn;
            }
            stale=f.register_continuation(f.generation());copy=stale;
            external=f.try_retain_external(f.generation());
            need(external.valid()&&f.close()&&!f.retirement_ready());
            need(!stale.active()&&!copy.close());
            need(ledger.bytes==bytes&&ledger.frees==0);
        }
        // Owner destroyed, but external execution and weak ticket copies retain storage.
        need(external.valid()&&!stale.active()&&ledger.bytes>0&&ledger.frees==0);
        std::thread terminal([&]{need(external.close()&&!external.close());});terminal.join();
        // The weak control block is still allocated, even after physical execution ends.
        need(ledger.bytes>0&&ledger.frees==0&&!copy.active());
        stale=F::Ticket{};need(ledger.bytes>0&&ledger.frees==0);
        copy=F::Ticket{};
        need(ledger.bytes==0&&ledger.allocs==ledger.frees);
        ++retired;
    }
    Ledger denied;denied.fail=true;bool threw=false;
    try{F f(std::allocator_arg,Tracking<std::byte>(denied));}catch(const std::bad_alloc&){threw=true;}
    need(threw&&denied.allocs==0&&denied.frees==0&&denied.bytes==0);
    std::cout<<"ACTUAL_ALLOCATOR_LIFETIME_PASS churn="<<churn<<" retired="<<retired<<" allocation_failure=1\n";
}
