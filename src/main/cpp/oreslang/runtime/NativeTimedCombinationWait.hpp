#pragma once
#include "oreslang/runtime/NativePolicyCombinationWait.hpp"
#include "oreslang/runtime/NativeTimerQueue.hpp"

namespace oreslang::runtime {

// Host-only adapter for the existing monotonic CONTROL timer queue. No
// callbacks or executable pointers enter the queue. A trusted serialized
// owner routes Expired receipts, revalidates actor authority separately,
// then pumps. The queue and channels must outlive this adapter.
template <std::size_t N, std::size_t History, std::size_t Capacity,
          std::size_t MaxWaiters = 64>
class NativeTimedCombinationWait final {
    using Channel = NativeSelectableI64Channel<Capacity, MaxWaiters>;
    using Wait = NativePolicyCombinationWait<N, History, Capacity, MaxWaiters>;
    using I = std::int64_t;
public:
    struct Step {
        typename Wait::Step wait;
        std::optional<NativeTimerQueue::Expired> timer;
    };
private:
    NativeTimerQueue& timers_;
    Wait wait_;
    std::optional<NativeTimerQueue::Expired> pending_;
    bool closed_ = false;
    std::atomic<bool> busy_{false};
    struct Gate {
        std::atomic<bool>& flag;
        explicit Gate(std::atomic<bool>& f) : flag(f) {
            if (flag.exchange(true,std::memory_order_acquire))
                throw std::logic_error("timed combination requires serialized owner");
        }
        ~Gate(){flag.store(false,std::memory_order_release);}
    };
    void revoke() {
        if (pending_) {
            (void)timers_.revoke_before_dispatch(pending_->handle);
            pending_.reset();
        }
    }
public:
    NativeTimedCombinationWait(const std::array<Channel*,N>& channels,
            std::size_t quorum, oreslang::ReadyPolicyConfig config,
            NativeTimerQueue& timers)
        : timers_(timers), wait_(channels,quorum,config) {}
    NativeTimedCombinationWait(const NativeTimedCombinationWait&) = delete;
    NativeTimedCombinationWait& operator=(const NativeTimedCombinationWait&) = delete;
    ~NativeTimedCombinationWait(){revoke();}

    Step pump(I now) {
        Gate guard(busy_);
        if (closed_) throw std::logic_error("timed combination closed");
        if (now<0) throw std::invalid_argument("negative clock");
        auto result=wait_.pump(now);
        if(result.outcome.next_tick<0){
            revoke();
            return {result,std::nullopt};
        }
        auto deadline=static_cast<std::uint64_t>(result.outcome.next_tick);
        // Reuse the exact same timer for an unchanged policy deadline.
        if(pending_ && pending_->deadline_ns==deadline)
            return {result,pending_};
        revoke();
        auto handle=timers_.arm_after_atto(now,result.outcome.next_tick-now);
        pending_=NativeTimerQueue::Expired{handle,deadline};
        return {result,pending_};
    }

    // Called by the existing CONTROL dispatcher with a trusted time sample.
    // Reject wrong-domain, old, early, forged-deadline and duplicate receipts.
    // True means advisory notification only; never runs or commits a guest.
    bool notify_timer(NativeTimerQueue::Expired expired,I now) {
        Gate guard(busy_);
        if(closed_||now<0||!pending_||!(pending_->handle==expired.handle)||
           pending_->deadline_ns!=expired.deadline_ns||
           static_cast<std::uint64_t>(now)<expired.deadline_ns)
            return false;
        if(!timers_.claim_delivery(expired.handle))return false;
        pending_.reset();
        return true;
    }
    void close(){
        Gate guard(busy_);
        if(closed_)return;
        closed_=true;
        revoke();
        wait_.close();
    }
};
} // namespace oreslang::runtime
