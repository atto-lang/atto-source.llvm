#pragma once
#include "SingleSpaceGate.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>

namespace oreslang::runtime {
// Host-only transport of scalar completion metadata. Neither a ticket nor a
// generation here is a guest-entry capability; consumers validate receipts.
struct CompletionRecord {
    std::uint64_t ticket=0, generation=0, value=0;
};

template<std::size_t Capacity> class OwnerCompletionInbox {
    static_assert(Capacity>0 && Capacity<=65536, "bounded inbox capacity");
    SingleSpaceGate gate_;
    std::mutex lock_;
    std::array<CompletionRecord,Capacity> queue_{};
    std::size_t head_=0, tail_=0, queued_=0;
    bool sealed_=false;
    std::atomic<bool> active_{false};
    struct CompletionExit {
        std::atomic<bool>& active;
        ~CompletionExit() noexcept {active.store(false,std::memory_order_release);}
    };
    static std::size_t advance(std::size_t i) noexcept {
        return i+1==Capacity?0:i+1;
    }
public:
    enum class Post { accepted, busy, full, sealed, invalid };
    enum class Drain { ran, busy, empty, foreign };
    enum class Seal { sealed, busy };
    enum class Status { busy, open, pending, drained };
    // Construct on the owner lane; retain the object through physical caller
    // exit. A failed try_lock is retryable, never an acknowledged admission.
    Post try_post(CompletionRecord record) {
        if(record.ticket==0 || record.generation==0)return Post::invalid;
        std::unique_lock<std::mutex> hold(lock_,std::try_to_lock);
        if(!hold.owns_lock())return Post::busy;
        if(sealed_)return Post::sealed;
        if(queued_+static_cast<std::size_t>(active_.load(std::memory_order_acquire))>=Capacity)return Post::full;
        queue_[tail_]=record;tail_=advance(tail_);++queued_;
        return Post::accepted;
    }
    // Only the owner can consume. A callback is invoked outside the queue
    // lock. Capacity stays charged until its complete return/unwind. Each
    // accepted record is consumed at most once, including throwing callbacks.
    template<class F> Drain try_drain_one(F&& consume) {
        Drain result=Drain::busy;
        const auto admission=gate_.try_run([&]{
            CompletionRecord record;
            {
                std::unique_lock<std::mutex> hold(lock_,std::try_to_lock);
                if(!hold.owns_lock())return;
                if(queued_==0){result=Drain::empty;return;}
                active_.store(true,std::memory_order_release);
                record=queue_[head_];queue_[head_]={};head_=advance(head_);--queued_;
            }
            CompletionExit exit{active_};
            std::forward<F>(consume)(record);
            result=Drain::ran;
        });
        if(admission==SingleSpaceGate::Result::foreign)return Drain::foreign;
        return result;
    }
    Seal try_seal() {
        std::unique_lock<std::mutex> hold(lock_,std::try_to_lock);
        if(!hold.owns_lock())return Seal::busy;
        sealed_=true;return Seal::sealed;
    }
    // Queue drain observation, not OS-thread retirement or caller quiescence.
    Status try_status() {
        std::unique_lock<std::mutex> hold(lock_,std::try_to_lock);
        if(!hold.owns_lock())return Status::busy;
        if(!sealed_)return Status::open;
        return queued_==0 && !active_.load(std::memory_order_acquire)?Status::drained:Status::pending;
    }
};
} // namespace oreslang::runtime
