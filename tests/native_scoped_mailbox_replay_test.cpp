#include "oreslang/runtime/TrustedActorScopedAdtMailboxV1.hpp"
#include <atomic>
#include <iostream>
#include <thread>
using namespace oreslang::runtime;
using Box=TrustedActorScopedAdtMailboxV1;
static void require(bool ok) { if(!ok) throw std::runtime_error("scoped replay invariant"); }
template<class F> static void denied(F f) { bool no=false; try { f(); } catch(const std::logic_error&) {no=true;} require(no); }
int main() {
    auto pool=std::make_shared<TrustedActorBufferPool>(1,4096,32);
    const TrustedBufferActor receiver{2,1}, replacement{2,2};
    const Box::Value value=Box::Box::Wire::SomeOk{42};
    const Box::Id a{1,1,1,2,1},b{1,1,2,2,1},c{1,1,3,2,1};
    Box box(pool,receiver,2,3);
    box.send(b,value);box.send(a,value);
    denied([&]{box.send(c,value);});
    require(box.pending()==2);
    auto expect=Box::Head{Box::Message{b,value}};
    for(auto wrong: {a,Box::Id{9,1,2,2,1},Box::Id{1,9,2,2,1},Box::Id{1,1,2,9,1},Box::Id{1,1,2,2,9}}) {
        require(!box.replay_poll(receiver,Box::Message{wrong,value}));
        require(box.pending()==2 && box.replay_head(receiver)==expect);
    }
    require(!box.replay_poll(receiver,Box::Message{b,Box::Box::Wire::None{}}));
    denied([&]{(void)box.replay_poll(replacement,expect);});
    require(box.replay_poll(receiver,expect).has_value());
    denied([&]{box.send(b,value);});
    box.send(c,value);
    require(box.replay_poll(receiver,Box::Message{a,value}).has_value());
    box.close_graceful();
    require(box.replay_poll(receiver,Box::Message{c,value}).has_value());
    require(box.replay_head(receiver)==Box::Head{Box::Status::Closed});
    require(pool->used_bytes()==0);
    for(unsigned i=0;i<128;++i) {
        Box raced(pool,replacement,1,1);
        denied([&]{raced.send(a,value);});
        const Box::Id fresh{1,1,1,2,2};
        raced.send(fresh,value);
        const auto observed=raced.replay_head(replacement);
        std::atomic<unsigned> received{0};
        auto consume=[&]{ if(raced.replay_poll(replacement,observed))++received; };
        std::thread x(consume),y(consume);x.join();y.join();
        require(received==1 && raced.pending()==0 && pool->used_bytes()==0);
        denied([&]{raced.send(Box::Id{1,1,2,2,2},value);});
        require(raced.abort()==0);
    }
    Box aborted(pool,receiver,1,1);
    aborted.send(a,value);auto old=aborted.replay_head(receiver);
    require(aborted.abort()==1 && !aborted.replay_poll(receiver,old));
    require(pool->used_bytes()==0);
    std::cout<<"SCOPED_NATIVE_REPLAY_PASS races=128\n";
}
