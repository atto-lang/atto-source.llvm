#include "oreslang/runtime/NativeTimerQueue.hpp"
#include "oreslang/runtime/TrustedActorAdtMailboxV1.hpp"
#include <array>
#include <iostream>
#include <stdexcept>
#include <vector>
using namespace oreslang::runtime;
using Box = TrustedActorAdtMailboxV1;
using Wire = Box::Wire;
enum class Choice { Response, Timeout };
struct Step {
    std::vector<Choice> enabled;
    Choice selected;
    unsigned terminals;
    bool operator==(const Step& o) const {
        return enabled == o.enabled && selected == o.selected && terminals == o.terminals;
    }
};
static void require(bool ok) {
    if (!ok) throw std::runtime_error("composition invariant failed");
}
static std::vector<Step> run(std::array<Choice,2> order, bool faulty) {
    const TrustedBufferActor sender{1,1}, receiver{2,1};
    auto pool=std::make_shared<TrustedActorBufferPool>(1,4096,4);
    Box box(pool,receiver,1);
    box.send(sender,Wire::SomeOk{42});
    NativeTimerQueue timer(1);
    const auto token=timer.arm_after(0,100);
    unsigned terminals=0;
    std::optional<Choice> winner;
    std::vector<Step> trace;
    for (const auto selected : order) {
        std::vector<Choice> enabled;
        const Box::ReplayHead response=Box::ReplayMessage{1,Wire::SomeOk{42}};
        const NativeTimerQueue::Expired expiry{token,100};
        if (box.replay_head(receiver)==response) enabled.push_back(Choice::Response);
        if (auto due=timer.next_due_at(100); due && due->handle==token && due->deadline_ns==100)
            enabled.push_back(Choice::Timeout);
        require(std::find(enabled.begin(),enabled.end(),selected)!=enabled.end());
        if (selected==Choice::Response) {
            const auto before=pool->used_bytes();
            require(!box.replay_poll(receiver,Box::ReplayMessage{2,Wire::SomeOk{42}}));
            require(box.pending()==1 && pool->used_bytes()==before);
            auto out=box.replay_poll(receiver,response);
            require(out && std::get<Box::Value>(*out)==Box::Value{Wire::SomeOk{42}});
        } else {
            require(!timer.replay_poll_one(100,{token,99}));
            require(timer.pending()==1 && timer.outstanding()==1);
            require(!timer.claim_delivery(token));
            require(timer.replay_poll_one(100,expiry));
            require(timer.pending()==0 && timer.outstanding()==1);
            require(timer.claim_delivery(token));
            require(!timer.claim_delivery(token));
        }
        if (!winner) { winner=selected; ++terminals; }
        else if (faulty && *winner==Choice::Timeout && selected==Choice::Response) ++terminals;
        trace.push_back({enabled,selected,terminals});
    }
    require(box.pending()==0 && pool->used_bytes()==0 && timer.outstanding()==0);
    return trace;
}
int main() {
    unsigned cases=0, replayed=0, failures=0;
    for (const auto order : {std::array{Choice::Response,Choice::Timeout},
                             std::array{Choice::Timeout,Choice::Response}}) {
        for (bool faulty : {false,true}) {
            const auto first=run(order,faulty);
            const bool failed=faulty && order[0]==Choice::Timeout;
            require(first.size()==2 && first[0].enabled.size()==2 && first[1].enabled.size()==1);
            require(first.back().terminals==(failed?2u:1u));
            for (unsigned i=0;i<2;++i) { require(run(order,faulty)==first); ++replayed; }
            if (failed) {
                ++failures;
                const auto repair=run(order,false);
                require(repair[0]==first[0] && !(repair[1]==first[1]));
                require(repair.back().terminals==1);
            }
            ++cases;
        }
    }
    require(cases==4 && replayed==8 && failures==1);
    std::cout<<"NATIVE_TIMER_MAILBOX_REPLAY_PASS cases=4 replays=8 failures=1 guest=no\n";
}
