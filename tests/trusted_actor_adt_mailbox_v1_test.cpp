#include "oreslang/runtime/TrustedActorAdtMailboxV1.hpp"
#include <atomic>
#include <iostream>
#include <thread>
#include <set>
using namespace oreslang::runtime;
using Box=TrustedActorAdtMailboxV1;
using Wire=Box::Wire;
void check(bool b){if(!b)throw std::logic_error("ADT mailbox invariant");}
template<class F>void deny(F f){try{f();}catch(const std::exception&){return;}throw std::logic_error("expected denial");}
int main(){
    const TrustedBufferActor a{1,1},b{2,1},c{3,1},stale{2,2};
    auto p=std::make_shared<TrustedActorBufferPool>(1,4096,300);
    Box m(p,b,1);
    m.send(a,Wire::SomeOk{42});
    check(m.pending()==1&&p->used_bytes()==15);
    deny([&]{m.send(c,Wire::SomeErr{"é"});});
    check(m.pending()==1&&p->used_bytes()==15);
    deny([&]{(void)m.receive(stale);});
    check(m.receive(b)==Box::Value{Wire::SomeOk{42}}&&p->used_bytes()==0);
    deny([&]{m.send(a,Wire::SomeErr{std::string(257,'x')});});
    check(p->used_bytes()==0);
    m.send(a,Wire::None{});m.close();check(p->used_bytes()==0);
    deny([&]{m.send(c,Wire::None{});});check(p->used_bytes()==0);
    Box raced(p,b,128);std::atomic<unsigned> accepted{0};
    std::thread t1([&]{for(int i=0;i<128;++i){try{raced.send(a,Wire::SomeOk{i});++accepted;}catch(const std::logic_error&){} }});
    std::thread t2([&]{for(int i=128;i<256;++i){try{raced.send(c,Wire::SomeOk{i});++accepted;}catch(const std::logic_error&){} }});
    t1.join();t2.join();
    check(accepted==128&&raced.pending()==128&&p->used_bytes()==1920);
    std::set<std::int64_t> seen;
    while(raced.pending())check(seen.insert(std::get<Wire::SomeOk>(raced.receive(b)).value).second);
    check(seen.size()==128&&p->used_bytes()==0);
    // Closed/accepted race must reclaim staging as well as admitted buffers.
    for(int i=0;i<64;++i){
        Box r(p,b,1);
        std::thread producer([&]{try{r.send(a,Wire::SomeOk{7});}catch(const std::logic_error&){}});
        std::thread closer([&]{r.close();});
        producer.join();closer.join();check(p->used_bytes()==0&&r.pending()==0);
    }
    std::cout<<"LLVM_ADT_BUFFER_MAILBOX_PASS|attempts=256|admitted=128|close_races=64|guest=no\n";
}
