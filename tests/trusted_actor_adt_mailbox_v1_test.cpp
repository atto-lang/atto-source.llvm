#include "oreslang/runtime/TrustedActorAdtMailboxV1.hpp"
#include "actor_mailbox_concurrent_history_v1.hpp"
#include <atomic>
#include <iostream>
#include <thread>
#include <set>
using namespace oreslang::runtime;
using Box=TrustedActorAdtMailboxV1;
using Wire=Box::Wire;
void check(bool b){if(!b)throw std::logic_error("ADT mailbox invariant");}
template<class F>void deny(F f){try{f();}catch(const std::exception&){return;}throw std::logic_error("expected denial");}
namespace history = atto_mailbox_history_v1;
struct NativeHistoryAdapter {
    const TrustedBufferActor sender{1,1}, recipient{2,1};
    std::shared_ptr<TrustedActorBufferPool> pool=std::make_shared<TrustedActorBufferPool>(1,4096,32);
    Box box{pool,recipient,2};
    history::Outcome execute(history::Input in) {
        using history::Kind;using history::Op;
        switch(in.op){
        case Op::Send:
            try{box.send(sender,Wire::SomeOk{in.value});return {Kind::Ok};}
            catch(const std::logic_error& e){
                const std::string message=e.what();
                if(message=="buffer mailbox closed")return {Kind::Closed};
                if(message=="buffer mailbox full")return {Kind::Full};
                throw;
            }
        case Op::Poll:{
            const auto out=box.poll(recipient);
            if(const auto* v=std::get_if<Box::Value>(&out))return {Kind::Message,static_cast<int>(std::get<Wire::SomeOk>(*v).value)};
            return {std::get<Box::PollStatus>(out)==Box::PollStatus::Closed?Kind::Closed:Kind::Empty};
        }
        case Op::Close:box.close_graceful();return {Kind::Ok};
        case Op::Abort:return {Kind::Discarded,static_cast<int>(box.abort())};
        }
        throw std::logic_error("unknown history operation");
    }
    history::State drain_state(){
        history::State s;
        for(unsigned i=0;i<3;++i){
            const auto out=execute({history::Op::Poll});
            if(out.kind==history::Kind::Message){s.queue.push_back(out.value);continue;}
            history::require(out.kind==history::Kind::Closed||out.kind==history::Kind::Empty,"invalid terminal observation");
            s.closed=out.kind==history::Kind::Closed;
            history::require(pool->used_bytes()==0&&box.pending()==0,"native residual credits");
            return s;
        }
        throw std::logic_error("native residual queue exceeded capacity");
    }
};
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
    // Graceful closure preserves FIFO and bytes until the values are polled.
    {
        Box graceful(p,b,3);
        using Status=Box::PollStatus;
        graceful.send(a,Wire::SomeOk{17});
        graceful.send(c,Wire::None{});
        graceful.send(a,Wire::SomeErr{"é"});
        graceful.close_graceful();graceful.close_graceful();
        check(graceful.pending()==3&&p->used_bytes()==33);
        deny([&]{graceful.send(a,Wire::None{});});
        check(graceful.pending()==3&&p->used_bytes()==33);
        check(std::get<Box::Value>(graceful.poll(b))==Box::Value{Wire::SomeOk{17}});
        check(p->used_bytes()==18);
        check(std::get<Box::Value>(graceful.poll(b))==Box::Value{Wire::None{}});
        check(std::get<Box::Value>(graceful.poll(b))==Box::Value{Wire::SomeErr{"é"}});
        check(std::get<Status>(graceful.poll(b))==Status::Closed);
        check(graceful.abort()==0&&p->used_bytes()==0);
    }
    // Abort can escalate graceful shutdown, with exactly one discard owner.
    for(int i=0;i<64;++i){
        Box r(p,b,2);
        r.send(a,Wire::None{});r.send(c,Wire::SomeOk{42});
        r.close_graceful();
        std::size_t first=0,second=0;
        std::thread x([&]{first=r.abort();}),y([&]{second=r.abort();});
        x.join();y.join();
        check(first+second==2&&r.pending()==0&&p->used_bytes()==0);
        check(std::get<Box::PollStatus>(r.poll(b))==Box::PollStatus::Closed);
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
    history::run([]{return NativeHistoryAdapter{};});
    std::cout<<"LLVM_ADT_BUFFER_MAILBOX_PASS|attempts=256|admitted=128|close_races=64|guest=no\n";
}
