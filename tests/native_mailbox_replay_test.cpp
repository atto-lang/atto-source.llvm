#include "oreslang/runtime/TrustedActorAdtMailboxV1.hpp"
#include <atomic>
#include <iostream>
#include <thread>
using namespace oreslang::runtime;
using Box = TrustedActorAdtMailboxV1;
using Wire = Box::Wire;
using Status = Box::PollStatus;

static void require(bool ok) {
    if (!ok) throw std::runtime_error("mailbox replay invariant failed");
}

int main() {
    const TrustedBufferActor sender{1,1}, receiver{2,1}, stale{2,2};
    auto pool = std::make_shared<TrustedActorBufferPool>(1,4096,32);
    Box box(pool,receiver,2);
    require(box.replay_head(receiver)==Box::ReplayHead{Status::OpenEmpty});
    require(!box.replay_poll(receiver,Status::Closed));
    for (unsigned cycle=0; cycle<128; ++cycle) {
        const Box::Value value=Wire::SomeOk{42};
        box.send(sender,value);
        box.send(sender,value);
        for (unsigned offset=0; offset<2; ++offset) {
            const std::uint64_t serial=2*cycle+offset+1;
            const Box::ReplayHead expected=Box::ReplayMessage{serial,value};
            require(box.replay_head(receiver)==expected);
            const auto pending=box.pending(), bytes=pool->used_bytes();
            require(!box.replay_poll(receiver,Box::ReplayMessage{serial+1,value}));
            require(!box.replay_poll(receiver,Box::ReplayMessage{serial,Wire::SomeOk{43}}));
            require(!box.replay_poll(receiver,Status::OpenEmpty));
            require(!box.replay_poll(receiver,Status::Closed));
            bool denied=false;
            try { (void)box.replay_poll(stale,expected); }
            catch (const std::logic_error&) { denied=true; }
            require(denied);
            require(box.pending()==pending && pool->used_bytes()==bytes);
            require(box.replay_head(receiver)==expected);
            auto result=box.replay_poll(receiver,expected);
            require(result && std::get<Box::Value>(*result)==value);
            require(pool->used_bytes()==bytes-15);
            require(!box.replay_poll(receiver,expected));
        }
    }
    require(pool->used_bytes()==0);
    box.send(sender,Wire::None{});
    const auto last=box.replay_head(receiver);
    box.close_graceful();
    require(box.replay_head(receiver)==last);
    require(box.replay_poll(receiver,last).has_value());
    require(box.replay_head(receiver)==Box::ReplayHead{Status::Closed});
    require(!box.replay_poll(receiver,Status::OpenEmpty));
    auto terminal=box.replay_poll(receiver,Status::Closed);
    require(terminal && std::get<Status>(*terminal)==Status::Closed);
    require(pool->used_bytes()==0);

    for (unsigned i=0; i<256; ++i) {
        Box raced(pool,receiver,1);
        raced.send(sender,Wire::SomeOk{7});
        auto expected=raced.replay_head(receiver);
        std::atomic<unsigned> delivered{0};
        auto consume=[&]{
            if (auto out=raced.replay_poll(receiver,expected)) {
                require(std::get<Box::Value>(*out)==Box::Value{Wire::SomeOk{7}});
                ++delivered;
            }
        };
        std::thread a(consume), b(consume);
        a.join(); b.join();
        require(delivered==1 && raced.pending()==0 && pool->used_bytes()==0);
        raced.send(sender,Wire::None{});
        const auto abandoned=raced.replay_head(receiver);
        require(raced.abort()==1);
        require(!raced.replay_poll(receiver,abandoned));
        require(raced.replay_head(receiver)==Box::ReplayHead{Status::Closed});
        require(pool->used_bytes()==0);
    }
    std::cout<<"NATIVE_MAILBOX_REPLAY_PASS matched=256 cycles=128 races=256\n";
}
