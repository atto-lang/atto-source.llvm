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
    // Typed poll is an atomic dequeue and never a handler completion receipt.
    {
        Box typed(p,b,2);
        using Status=Box::PollStatus;
        check(std::get<Status>(typed.poll(b))==Status::OpenEmpty);
        typed.send(a,Wire::None{});
        typed.send(c,Wire::SomeOk{9});
        deny([&]{(void)typed.poll(stale);});
        check(typed.pending()==2&&p->used_bytes()==22);
        check(std::get<Box::Value>(typed.poll(b))==Box::Value{Wire::None{}});
        check(std::get<Box::Value>(typed.poll(b))==Box::Value{Wire::SomeOk{9}});
        check(std::get<Status>(typed.poll(b))==Status::OpenEmpty&&p->used_bytes()==0);
        typed.send(a,Wire::SomeOk{10});
        typed.close();
        check(std::get<Status>(typed.poll(b))==Status::Closed);
        deny([&]{(void)typed.poll(stale);});
        check(p->used_bytes()==0&&typed.pending()==0);
        deny([&]{(void)typed.receive(b);});
    }
    // Concurrent consumers cannot both dequeue the same admitted message.
    for(int i=0;i<64;++i){
        Box typed(p,b,1);
        typed.send(a,Wire::SomeOk{7});
        std::atomic<unsigned> values{0}, empty{0};
        auto reader=[&]{
            auto result=typed.poll(b);
            if(auto* value=std::get_if<Box::Value>(&result)){
                check(*value==Box::Value{Wire::SomeOk{7}});++values;
            }else{
                check(std::get<Box::PollStatus>(result)==Box::PollStatus::OpenEmpty);++empty;
            }
        };
        std::thread one(reader),two(reader);one.join();two.join();
        check(values==1&&empty==1&&typed.pending()==0&&p->used_bytes()==0);
    }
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
