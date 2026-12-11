#pragma once
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <memory>
#include <thread>

namespace oreslang::runtime {
// Host notification only. One non-replaceable owner, one consumer. A wake is
// a hint to recheck queues, not a completion receipt or an execution lease.
// Retain the object until all callers have physically left. Only idle host
// code may wait; the guest must not hold an execution lease while waiting.
class OwnerWakeLatch {
    std::mutex lock_;
    std::condition_variable cv_;
    bool pending_=false, closed_=false;
    struct Identity {};
    static std::shared_ptr<const Identity>& identity() noexcept {
        static thread_local std::shared_ptr<const Identity> id;
        return id;
    }
    static std::shared_ptr<const Identity> bind_owner() {
        auto& id=identity();
        if(!id)id=std::make_shared<const Identity>();
        return id;
    }
    // Retain the identity across owner exit; thread IDs cannot recycle it.
    const std::shared_ptr<const Identity> owner_=bind_owner();
public:
    enum class Wait { ready, closed, timeout, foreign };
    // Publish queue metadata before signaling. Coalescing is intentional.
    // Mutex acquisition can block: not a lock-free or hard-RT primitive.
    bool signal() {
        {
            std::lock_guard<std::mutex> hold(lock_);
            if(closed_)return false;
            pending_=true;
        }
        cv_.notify_one();
        return true;
    }
    // Stop accepting signals; preserve any pending hint for final drain.
    void close() {
        {
            std::lock_guard<std::mutex> hold(lock_);
            closed_=true;
        }
        cv_.notify_all();
    }
    Wait wait_for(std::chrono::milliseconds timeout) {
        if(identity().get()!=owner_.get())return Wait::foreign;
        std::unique_lock<std::mutex> hold(lock_);
        if(!cv_.wait_for(hold,timeout,[&]{return pending_||closed_;}))return Wait::timeout;
        if(pending_){pending_=false;return Wait::ready;}
        return Wait::closed;
    }
};
} // namespace oreslang::runtime
