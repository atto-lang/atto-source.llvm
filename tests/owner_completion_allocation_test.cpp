// Standalone Linux C++17 replacement-new probe. Counts C++ allocation
// entry points, not direct malloc, OS allocations, startup or contended paths.
#include "OwnerCompletionPump.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <new>
namespace {
std::atomic<std::size_t> calls{0};
void* allocate(std::size_t n) {
    calls.fetch_add(1,std::memory_order_relaxed);
    if(auto p=std::malloc(n?n:1))return p;
    throw std::bad_alloc();
}
void* aligned_allocate(std::size_t n,std::size_t a) {
    calls.fetch_add(1,std::memory_order_relaxed);
    void* p=nullptr;
    if(posix_memalign(&p,a,n?n:1)==0)return p;
    throw std::bad_alloc();
}
void check(bool ok){if(!ok)std::abort();}
}
void* operator new(std::size_t n){return allocate(n);}
void* operator new[](std::size_t n){return allocate(n);}
void* operator new(std::size_t n,std::align_val_t a){return aligned_allocate(n,static_cast<std::size_t>(a));}
void* operator new[](std::size_t n,std::align_val_t a){return aligned_allocate(n,static_cast<std::size_t>(a));}
void operator delete(void* p) noexcept{std::free(p);}
void operator delete[](void* p) noexcept{std::free(p);}
void operator delete(void* p,std::size_t) noexcept{std::free(p);}
void operator delete[](void* p,std::size_t) noexcept{std::free(p);}
void operator delete(void* p,std::align_val_t) noexcept{std::free(p);}
void operator delete[](void* p,std::align_val_t) noexcept{std::free(p);}
void operator delete(void* p,std::size_t,std::align_val_t) noexcept{std::free(p);}
void operator delete[](void* p,std::size_t,std::align_val_t) noexcept{std::free(p);}
using namespace oreslang::runtime;
using namespace std::chrono_literals;
using P=OwnerCompletionPump<1>;
void batch(P& p,std::size_t n) {
    for(std::size_t i=0;i<n;++i){
        auto t=p.reserve();check(t.has_value());auto copy=*t;
        check(p.complete(*t,i));
        check(p.run_one(0ms,[&](auto v){check(v==i);})==P::Result::ran);
        auto c=p.reserve();check(c.has_value());
        check(!p.complete(copy,0)&&!p.cancel(copy));
        check(p.cancel(*c)&&!p.cancel(*c));
    }
}
int main(){
    const auto start=calls.load(std::memory_order_relaxed);
    void* (*volatile alloc)(std::size_t)=::operator new;
    void* (*volatile align_alloc)(std::size_t,std::align_val_t)=::operator new;
    auto a=alloc(8);auto b=align_alloc(64,std::align_val_t{64});
    check(a&&b&&calls.load(std::memory_order_relaxed)==start+2);
    ::operator delete(a);::operator delete(b,std::align_val_t{64});
    P p;batch(p,32768);
    const auto before=calls.load(std::memory_order_relaxed);
    batch(p,65536);
    const auto delta=calls.load(std::memory_order_relaxed)-before;
    check(delta==0);
    p.seal();check(p.run_one(0ms,[](auto){check(false);})==P::Result::drained);
    std::cout<<"NATIVE_OWNER_ALLOC_PASS reservations=131072 completions=65536 cancellations=65536 new_calls="<<delta<<" controls=2\n";
}
