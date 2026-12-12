#include "OwnerCompletionPump.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
static void check(bool b){if(!b)std::abort();}
// After two serial cycles through N slots, all N must still support
// their final generation. A LIFO free stack fails this for N>1.
template<std::size_t N> static void balanced_reuse(){
    using P=OwnerCompletionPump<N,3>;P p;
    for(std::size_t i=0;i<2*N;++i){auto t=p.reserve();check(t.has_value());check(p.cancel(*t));}
    std::vector<typename P::Ticket> last;last.reserve(N);
    for(std::size_t i=0;i<N;++i){auto t=p.reserve();check(t.has_value());last.push_back(*t);}
    check(!p.reserve());
    for(const auto& t:last)check(p.cancel(t));
    check(!p.reserve());p.seal();check(p.run_one(0ms,[](auto){check(false);})==P::Result::drained);
}
int main(){
    balanced_reuse<1>();balanced_reuse<2>();balanced_reuse<3>();balanced_reuse<8>();
    balanced_reuse<17>();balanced_reuse<64>();

    using P=OwnerCompletionPump<1>;using R=P::Result;
    P p,q;check(p.can_dispatch_here());auto a=p.reserve();check(a.has_value());check(!p.reserve());
    check(!q.complete(*a,9));check(!q.cancel(*a));check(p.cancel(*a));
    auto b=p.reserve();check(b.has_value());check(!p.complete(*a,1));check(!p.cancel(*a));
    check(p.complete(*b,42));check(!p.complete(*b,43));check(!p.cancel(*b));
    std::thread foreign([&]{check(!p.can_dispatch_here());check(p.run_one(0ms,[](auto){check(false);})==R::foreign);});foreign.join();
    check(p.run_one(0ms,[&](auto v){check(v==42);check(!p.can_dispatch_here());check(!p.reserve());check(p.run_one(0ms,[](auto){check(false);})==R::busy);})==R::ran);
    check(p.can_dispatch_here());
    auto c=p.reserve();check(c.has_value());check(p.complete(*c,5));
    try{p.run_one(0ms,[](auto){throw std::runtime_error("callback");});check(false);}catch(const std::runtime_error&){}
    check(p.can_dispatch_here());
    auto d=p.reserve();check(d.has_value());p.seal();check(!p.reserve());
    check(p.run_one(0ms,[](auto){check(false);})==R::timeout);
    check(p.complete(*d,7));check(p.run_one(0ms,[](auto v){check(v==7);})==R::ran);
    check(p.run_one(0ms,[](auto){check(false);})==R::drained);
    P cancel;auto e=cancel.reserve();check(e.has_value());cancel.seal();
    std::thread canceler([&]{check(cancel.cancel(*e));});
    check(cancel.run_one(2s,[](auto){check(false);})==R::drained);canceler.join();
    // Race cancellation against completion: exactly one wins each reservation.
    for(unsigned i=0;i<256;++i){P race;auto t=race.reserve();check(t.has_value());std::atomic<unsigned> wins{0};
        std::thread x([&]{if(race.complete(*t,11))++wins;});std::thread y([&]{if(race.cancel(*t))++wins;});x.join();y.join();check(wins==1);race.seal();
        auto r=race.run_one(0ms,[](auto v){check(v==11);});check(r==R::ran||r==R::drained);check(race.run_one(0ms,[](auto){check(false);})==R::drained);
    }
    using Q=OwnerCompletionPump<8>;Q inbox;constexpr unsigned producers=4,each=5000;
    std::vector<std::thread> threads;
    for(unsigned i=0;i<producers;++i)threads.emplace_back([&,i]{for(unsigned n=1;n<=each;++n){
        for(;;){auto t=inbox.reserve();if(t){check(inbox.complete(*t,(std::uint64_t(i)<<32)|n));break;}std::this_thread::yield();}
    }});
    unsigned seen[producers]{},total=0;
    while(total<producers*each){auto r=inbox.run_one(2s,[&](auto v){auto i=v>>32;check(i<producers);check((v&0xffffffffu)==++seen[i]);++total;});check(r==Q::Result::ran);}
    for(auto& t:threads){t.join();}
    inbox.seal();check(inbox.run_one(0ms,[](auto){check(false);})==Q::Result::drained);
    // Exhaust all slots at a small generation limit through cancel, completion,
    // and exceptional unwind. None may return to the free stack a third time.
    using E=OwnerCompletionPump<8,2>;E exhausted;
    std::vector<E::Ticket> first,second;
    for(unsigned i=0;i<8;++i){auto t=exhausted.reserve();check(t.has_value());first.push_back(*t);}
    check(!exhausted.reserve());
    for(const auto& t:first)check(exhausted.cancel(t));
    for(unsigned i=0;i<8;++i){auto t=exhausted.reserve();check(t.has_value());second.push_back(*t);}
    check(!exhausted.reserve());
    for(const auto& t:first){check(!exhausted.cancel(t));check(!exhausted.complete(t,99));}
    for(unsigned i=0;i<8;++i){if(i%2==0)check(exhausted.cancel(second[i]));else check(exhausted.complete(second[i],i));}
    check(!exhausted.reserve());
    for(unsigned i=1;i<8;i+=2){
        if(i==3){try{exhausted.run_one(0ms,[&](auto v){check(v==i);throw std::runtime_error("exhaust");});check(false);}catch(const std::runtime_error&){}}
        else check(exhausted.run_one(0ms,[&](auto v){check(v==i);})==E::Result::ran);
        check(!exhausted.reserve());
    }
    for(const auto& t:second){check(!exhausted.cancel(t));check(!exhausted.complete(t,99));}
    exhausted.seal();check(exhausted.run_one(0ms,[](auto){check(false);})==E::Result::drained);
    std::cout<<"OWNER_PUMP_PASS "<<total<<" completions; 256 cancel/complete races; stale/foreign/exception/drain and 16 exhausted reservations checked\n";
}
