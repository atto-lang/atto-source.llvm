// Tests the included native reference, not the production LLVM runtime.
#define ATTO_STABLE_ARENA_TEST
#include "stable_generator_arena_replay.cpp"
#include <new>
#include <type_traits>
static_assert(!std::is_copy_constructible_v<Arena> && !std::is_move_constructible_v<Arena>);
static_assert(!std::is_copy_assignable_v<Arena> && !std::is_move_assignable_v<Arena>);
static thread_local bool measuring=false;
static thread_local std::size_t calls=0;
static void note(){if(measuring)++calls;}
static void* ordinary(std::size_t n){note();if(void* p=std::malloc(n?n:1))return p;throw std::bad_alloc();}
static void* aligned(std::size_t n,std::align_val_t a){note();void* p=nullptr;if(posix_memalign(&p,static_cast<std::size_t>(a),n?n:1)==0)return p;throw std::bad_alloc();}
void* operator new(std::size_t n){return ordinary(n);}
void* operator new[](std::size_t n){return ordinary(n);}
void* operator new(std::size_t n,std::align_val_t a){return aligned(n,a);}
void* operator new[](std::size_t n,std::align_val_t a){return aligned(n,a);}
void* operator new(std::size_t n,const std::nothrow_t&) noexcept{try{return ordinary(n);}catch(...){return nullptr;}}
void* operator new[](std::size_t n,const std::nothrow_t&) noexcept{try{return ordinary(n);}catch(...){return nullptr;}}
void* operator new(std::size_t n,std::align_val_t a,const std::nothrow_t&) noexcept{try{return aligned(n,a);}catch(...){return nullptr;}}
void* operator new[](std::size_t n,std::align_val_t a,const std::nothrow_t&) noexcept{try{return aligned(n,a);}catch(...){return nullptr;}}
[[gnu::noinline]] static void release(void* p) noexcept{std::free(p);}
void operator delete(void* p) noexcept{release(p);}
void operator delete[](void* p) noexcept{release(p);}
void operator delete(void* p,std::size_t) noexcept{release(p);}
void operator delete[](void* p,std::size_t) noexcept{release(p);}
void operator delete(void* p,std::align_val_t) noexcept{release(p);}
void operator delete[](void* p,std::align_val_t) noexcept{release(p);}
void operator delete(void* p,std::size_t,std::align_val_t) noexcept{release(p);}
void operator delete[](void* p,std::size_t,std::align_val_t) noexcept{release(p);}
void operator delete(void* p,const std::nothrow_t&) noexcept{release(p);}
void operator delete[](void* p,const std::nothrow_t&) noexcept{release(p);}
void operator delete(void* p,std::align_val_t,const std::nothrow_t&) noexcept{release(p);}
void operator delete[](void* p,std::align_val_t,const std::nothrow_t&) noexcept{release(p);}
int main(){
    // Direct operator calls prevent an optimized-away allocation control.
    measuring=true;calls=0;
    auto p=::operator new(32);auto q=::operator new[](64,std::align_val_t(64),std::nothrow);
    check(p&&q&&calls==2);::operator delete(p);::operator delete[](q,std::align_val_t(64),std::nothrow);
    measuring=false;
    U steps=0,admit=0,deny=0,closed=0,stale=0,trimmed=0;
    for(int cap:{1,3,16,64}){
        Arena a(8+184*static_cast<U>(cap),cap,static_cast<V>(cap));
        Arena foreign(64,1,100+static_cast<V>(cap));const auto fr=foreign.alloc(0);check(fr.gen);
        std::array<Receipt,64> active{};U rng=0x9825a1fd;
        calls=0;measuring=true;
        for(U step=0;step<16384;++step){
            rng=rng*1664525U+1013904223U;const U i=(rng>>16)%static_cast<U>(cap);auto &r=active[i];
            if(r.gen){check(a.close(r));++closed;V v=0;check(!a.close(r)&&!a.read(r,0,v)&&!a.write(r,0,1));++stale;r={};}
            else {const U c=(rng>>24)%17;r=a.alloc(c);if(r.gen){++admit;if(c){V v=1;check(a.read(r,c-1,v)&&v==0);check(a.write(r,c-1,rng));check(a.read(r,c-1,v)&&v==rng);}check(!a.write(r,c,1));}else ++deny;}
            if(step%5==0)trimmed+=a.trim();
            check(!a.close(fr));a.audit();++steps;
        }
        for(auto r:active)if(r.gen){check(a.close(r));++closed;}
        for(U n=a.trim();n;n=a.trim())trimmed+=n;
        check(a.usage()==std::array<U,4>{});a.audit();check(calls==0);measuring=false;
    }
    Arena end(72,1,1000);end.seed_generation_for_test(std::numeric_limits<U>::max()-2);
    calls=0;measuring=true;
    auto x=end.alloc(1);check(x.gen==std::numeric_limits<U>::max()-1);check(end.write(x,0,99));check(end.close(x));check(end.trim()==64);
    auto y=end.alloc(1);check(y.id==x.id&&y.gen==std::numeric_limits<U>::max());V v=1;
    check(!end.close(x)&&!end.write(x,0,7)&&!end.read(x,0,v));check(end.read(y,0,v)&&v==0);
    auto before=end.usage();check(!end.alloc(1).gen&&end.usage()==before);check(end.close(y));check(end.trim()==64);
    before=end.usage();check(!end.alloc(1).gen&&end.usage()==before);end.audit();check(calls==0);measuring=false;
    check(admit==closed&&steps==65536);
    std::cout<<"STABLE_ARENA_NOALLOC_PASS steps="<<steps<<" admitted="<<admit<<" denied="<<deny<<" closed="<<closed<<" stale="<<stale<<" trimmed_bytes="<<trimmed<<" new_calls=0 generation_exhaustion=pass\n";
}
