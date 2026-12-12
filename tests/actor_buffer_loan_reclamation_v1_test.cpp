#include "oreslang/runtime/TrustedActorBufferPool.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <new>
#include <thread>

// Observe just the unique-sized vector allocation; no implementation hooks.
constexpr std::size_t payload=123457;
static std::atomic<void*> watched{nullptr};
static std::atomic<unsigned> freed{0};
void* operator new(std::size_t n){
    if(void* p=std::malloc(n?n:1)){
        if(n==payload){void* expected=nullptr;if(!watched.compare_exchange_strong(expected,p))std::abort();}
        return p;
    }
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
    if(p){void* expected=p;if(watched.compare_exchange_strong(expected,nullptr))++freed;std::free(p);}
}
void operator delete(void* p,std::size_t) noexcept {::operator delete(p);}
using namespace oreslang::runtime;
void check(bool b){if(!b)throw std::logic_error("loan reclamation invariant");}
template<class F>void deny(F f){try{f();}catch(const std::logic_error&){return;}throw std::logic_error("expected denial");}
int main(){
    TrustedBufferActor owner{1,1},reader{2,1},other{3,1};
    for(unsigned i=0;i<128;++i){
        TrustedActorBufferPool p(1,payload+7,2);
        auto h=p.allocate(owner,payload), unrelated=p.allocate(other,7);
        p.write(h,owner,0,73);p.write(unrelated,other,0,39);
        auto a=p.borrow_read(h,owner,reader), b=p.borrow_read(h,owner,reader);
        check(watched.load()!=nullptr&&freed==i);
        deny([&]{p.reclaim_actor(owner);});deny([&]{p.reclaim_actor(reader);});
        a.release();a.release();deny([&]{a.read(reader,0);});
        deny([&]{p.reclaim_actor(owner);});check(b.read(reader,0)==73);
        b.release();p.require_actor_quiescent(reader);p.reclaim_actor(owner);
        check(p.used_bytes()==7&&p.read(unrelated,other,0)==39);
        // Both released objects are still in scope. The payload must be freed now.
        check(watched.load()==nullptr&&freed==i+1);
        deny([&]{p.read(h,owner,0);});p.drop(unrelated,other);
    }
    {TrustedActorBufferPool p(1,payload,1);auto h=p.allocate(owner,payload);
     auto a=p.borrow_read(h,owner,reader);p.retire();check(watched.load()!=nullptr);
     deny([&]{a.read(reader,0);});a.release();check(watched.load()==nullptr&&freed==129);}
    for(unsigned i=0;i<128;++i){
        TrustedActorBufferPool p(1,payload,1);auto h=p.allocate(owner,payload);
        auto a=p.borrow_read(h,owner,reader);std::atomic<bool> go{false};
        bool reclaimed=false;
        std::thread release([&]{while(!go.load())std::this_thread::yield();a.release();});
        std::thread reclaim([&]{while(!go.load())std::this_thread::yield();
            try{p.reclaim_actor(owner);reclaimed=true;}catch(const std::logic_error&){}
            if(reclaimed)check(watched.load()==nullptr);
        });
        go=true;release.join();reclaim.join();
        if(!reclaimed)p.reclaim_actor(owner);
        check(watched.load()==nullptr&&freed==130+i&&p.used_bytes()==0);
    }
    std::cout<<"LOAN_RECLAMATION_PASS|normal=128|revoked=1|races=128\n";
}
