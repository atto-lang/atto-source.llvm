#include "oreslang/runtime/NativeTimerQueue.hpp"
#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
using oreslang::runtime::NativeTimerQueue;
using oreslang::runtime::NativeTimerHandle;

static void require(bool ok) {
    if (!ok) throw std::runtime_error("timer replay invariant failed");
}

int main() {
    std::size_t scenarios = 0, matched = 0, rejected = 0;
    for (unsigned a=0; a<3; ++a)
    for (unsigned b=0; b<3; ++b)
    for (unsigned c=0; c<3; ++c)
    for (unsigned mask=0; mask<8; ++mask)
    for (unsigned time=0; time<3; ++time) {
        NativeTimerQueue live(3), replay(3), foreign(3);
        std::vector<NativeTimerHandle> left, right;
        for (auto deadline : {a,b,c}) {
            left.push_back(live.arm_after(0, deadline));
            right.push_back(replay.arm_after(0, deadline));
        }
        auto other = foreign.arm_after(0,0);
        for (unsigned i=0; i<3; ++i) if (mask & (1u<<i)) {
            require(live.cancel(left[i]));
            require(replay.cancel(right[i]));
        }
        for (const auto& item : live.poll(time,3)) {
            auto expected = NativeTimerQueue::Expired{right[item.handle.id-1],item.deadline_ns};
            auto head = replay.next_due_at(time);
            require(head && head->handle == expected.handle && head->deadline_ns == expected.deadline_ns);
            const auto pending = replay.pending(), outstanding = replay.outstanding();
            for (const auto& wrong : {
                    NativeTimerQueue::Expired{other,expected.deadline_ns},
                    NativeTimerQueue::Expired{NativeTimerHandle{expected.handle.domain,99},expected.deadline_ns},
                    NativeTimerQueue::Expired{expected.handle,expected.deadline_ns+1}}) {
                require(!replay.replay_poll_one(time,wrong));
                require(replay.pending()==pending && replay.outstanding()==outstanding);
                require(!replay.claim_delivery(expected.handle));
                ++rejected;
            }
            require(replay.replay_poll_one(time,expected));
            require(replay.outstanding()==outstanding);
            require(!replay.replay_poll_one(time,expected));
            require(replay.claim_delivery(expected.handle));
            require(!replay.claim_delivery(expected.handle));
            require(live.claim_delivery(item.handle));
            ++matched;
        }
        require(!replay.next_due_at(time));
        require(!replay.replay_poll_one(time,{right[0],0}));
        ++rejected;
        require(replay.pending()==live.pending() && replay.outstanding()==live.outstanding());
        ++scenarios;
    }
    require(scenarios==648 && matched==648 && rejected==2592);
    // The validated expiry races cancellation under one lock. A ready token
    // still needs the separate scheduler claim, even after a matching replay.
    for (unsigned i=0; i<256; ++i) {
        NativeTimerQueue q(1);
        const auto h = q.arm_after(0,1);
        std::atomic<bool> cancelled{false};
        std::thread cancel([&]{cancelled.store(q.cancel(h));});
        const bool polled=q.replay_poll_one(1,{h,1});
        cancel.join();
        require(static_cast<unsigned>(polled)+static_cast<unsigned>(cancelled.load())==1);
        if (polled) require(q.claim_delivery(h));
        require(q.outstanding()==0);
        q.close();
        require(!q.replay_poll_one(1,{h,1}));
        require(!q.claim_delivery(h));
    }
    std::cout<<"NATIVE_TIMER_REPLAY_PASS scenarios=648 matched=648 denied=2592 races=256\n";
}
