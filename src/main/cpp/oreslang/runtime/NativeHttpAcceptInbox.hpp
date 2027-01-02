#pragma once

#include "oreslang/runtime/BoundedMpscQueue.hpp"
#include <cstdint>
#include <mutex>

namespace oreslang::runtime {

/* The source supervisor's accept waiter and inbox share a publication lock.
 * A producer must not wake the next accept after the just-published mail has
 * already been consumed by a direct (nonparked) accept. */
class NativeHttpAcceptInbox final {
public:
    explicit NativeHttpAcceptInbox(std::mutex& publication_mutex)
        : publication_mutex_(publication_mutex) {}

    template<typename Publish>
    bool push_and_publish(std::uint64_t slot, Publish publish) {
        std::lock_guard<std::mutex> lock(publication_mutex_);
        if (!queue_.try_push(slot)) return false;
        publish();
        return true;
    }

    bool try_pop(std::uint64_t& slot) {
        std::lock_guard<std::mutex> lock(publication_mutex_);
        return queue_.try_pop(slot);
    }

    // Only the single, scheduler-authenticated source-root lane may read
    // readiness. Producers never inspect the consumer cursor.
    bool has_ready() const noexcept { return queue_.has_ready(); }

private:
    std::mutex& publication_mutex_;
    BoundedMpscQueue<std::uint64_t, 2048> queue_;
};

} // namespace oreslang::runtime
