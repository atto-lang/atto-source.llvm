#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <new>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace oreslang::runtime {

/** Opaque timer identity. Both the owner domain and id must match. */
struct NativeTimerHandle {
    std::uint64_t domain = 0;
    std::uint64_t id = 0;
    friend bool operator==(NativeTimerHandle lhs, NativeTimerHandle rhs) noexcept {
        return lhs.domain == rhs.domain && lhs.id == rhs.id;
    }
};

/**
 * Bounded, monotonic, host-CONTROL timer queue.
 *
 * This queue never calls guest code or parks a carrier. Its owner supplies
 * timestamps from one steady/monotonic clock, polls expired handles, and
 * enqueues the matching pinned continuation onto its owning scheduler lane.
 * An expired handle by itself is NOT permission to execute a continuation.
 */
class NativeTimerQueue final {
public:
    struct Expired {
        NativeTimerHandle handle;
        std::uint64_t deadline_ns;
    };

    explicit NativeTimerQueue(std::size_t capacity = 4096)
        : capacity_(capacity), domain_(next_domain()) {
        if (capacity == 0) throw std::invalid_argument("timer capacity must be positive");
    }

    NativeTimerQueue(const NativeTimerQueue&) = delete;
    NativeTimerQueue& operator=(const NativeTimerQueue&) = delete;

    NativeTimerHandle arm_after(std::uint64_t now_ns, std::uint64_t delay_ns) {
        if (delay_ns > std::numeric_limits<std::uint64_t>::max() - now_ns) {
            throw std::overflow_error("timer deadline overflow");
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) throw std::logic_error("timer owner closed");
        // Polled-but-unclaimed handles still consume admission capacity.
        if (by_id_.size() + ready_.size() >= capacity_)
            throw std::length_error("timer admission full");
        if (next_id_ == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("timer identity exhausted");
        }
        const auto id = next_id_++;
        const auto deadline = now_ns + delay_ns;
        auto it = by_deadline_.emplace(Key{deadline, id}, 0).first;
        try {
            by_id_.emplace(id, it);
        } catch (...) {
            by_deadline_.erase(it);
            throw;
        }
        return NativeTimerHandle{domain_, id};
    }

    /**
     * Adapter for Atto std/time's current signed-i64 nanosecond values.
     * Enforce the guest's range BEFORE native unsigned arithmetic; never
     * turn negative timestamps/durations into enormous future deadlines.
     * The owner must obtain now_ns from its trusted monotonic clock, not
     * from an untrusted source-constructible Instant or ManualClock.
     *
     * This is a native runtime adapter, not source compiler lowering.
     */
    NativeTimerHandle arm_after_atto(std::int64_t now_ns, std::int64_t delay_ns) {
        if (now_ns < 0 || delay_ns < 0)
            throw std::invalid_argument("negative Atto timer timestamp or duration");
        if (now_ns > std::numeric_limits<std::int64_t>::max() - delay_ns)
            throw std::overflow_error("Atto signed timer deadline overflow");
        return arm_after(static_cast<std::uint64_t>(now_ns),
                         static_cast<std::uint64_t>(delay_ns));
    }

    /** Poll against a validated signed-i64 Atto clock reading. */
    std::vector<Expired> poll_atto(std::int64_t now_ns, std::size_t max_items) {
        if (now_ns < 0)
            throw std::invalid_argument("negative Atto monotonic clock reading");
        return poll(static_cast<std::uint64_t>(now_ns), max_items);
    }

    bool cancel(NativeTimerHandle handle) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (handle.domain != domain_ || closed_) return false;
        const auto found = by_id_.find(handle.id);
        if (found == by_id_.end()) return false;
        by_deadline_.erase(found->second);
        by_id_.erase(found);
        return true;
    }

    /** Revoke a timer before scheduler delivery, including polled ready tickets. */
    bool revoke_before_dispatch(NativeTimerHandle handle) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (handle.domain != domain_ || closed_) return false;
        const auto it = by_id_.find(handle.id);
        if (it != by_id_.end()) {
            by_deadline_.erase(it->second);
            by_id_.erase(it);
            return true;
        }
        return ready_.erase(handle.id) == 1;
    }

    /** Returns at most max_items expired handles; does NOT execute callbacks. */
    std::vector<Expired> poll(std::uint64_t now_ns, std::size_t max_items) {
        std::vector<Expired> result;
        if (max_items == 0) return result;
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return result;
        // Reserve only the due prefix. Polling before the first deadline
        // must not allocate a delivery buffer; sparse expiry must not size
        // the buffer from unrelated future timers. Count under the same lock
        // before changing registrations, preserving exception safety.
        std::size_t count = 0;
        for (auto it = by_deadline_.begin();
             it != by_deadline_.end() && count < max_items &&
             it->first.first <= now_ns; ++it) {
            ++count;
        }
        if (count == 0) return result;
        result.reserve(count);
        while (result.size() < max_items && !by_deadline_.empty()) {
            const auto it = by_deadline_.begin();
            if (it->first.first > now_ns) break;
            const auto deadline = it->first.first;
            const auto id = it->first.second;
            // Insert into the delivery registry BEFORE retiring the
            // pending registration, so an allocation failure cannot lose
            // a live timer. Delivery requires a separate exactly-once claim.
            try {
                ready_.insert(id);
            } catch (const std::bad_alloc&) {
                // Return the already-collected tokens. Throwing here would
                // destroy that result and strand their in-flight tickets.
                // The current due timer remains scheduled for a later poll.
                break;
            }
            result.push_back(Expired{NativeTimerHandle{domain_, id}, deadline});
            by_id_.erase(id);
            by_deadline_.erase(it);
        }
        return result;
    }

    /** Inspect the next due token under the queue lock, without consuming it.
     * The owner supplies the trusted clock. The returned token is advisory.
     */
    std::optional<Expired> next_due_at(std::uint64_t now_ns) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || by_deadline_.empty()) return std::nullopt;
        const auto& key = by_deadline_.begin()->first;
        if (key.first > now_ns) return std::nullopt;
        return Expired{NativeTimerHandle{domain_, key.second}, key.first};
    }

    /** Compare and move precisely the expected due token into ready_.
     * Recheck under the same lock as cancellation, close and ordinary poll.
     * No mutation on mismatch or allocation failure. Caller must separately
     * claim delivery and validate actor ownership before executing guest code.
     * Domain is the current runtime's domain, not a portable recorded ID.
     */
    bool replay_poll_one(std::uint64_t now_ns, Expired expected) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || expected.handle.domain != domain_ || by_deadline_.empty())
            return false;
        const auto it = by_deadline_.begin();
        const auto [deadline, id] = it->first;
        if (deadline > now_ns || deadline != expected.deadline_ns ||
            id != expected.handle.id)
            return false;
        try {
            if (!ready_.insert(id).second) return false;
        } catch (const std::bad_alloc&) {
            return false;
        }
        by_id_.erase(id);
        by_deadline_.erase(it);
        return true;
    }

    std::optional<std::uint64_t> next_deadline_ns() const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || by_deadline_.empty()) return std::nullopt;
        return by_deadline_.begin()->first.first;
    }

    /**
     * Called at scheduler CONTROL dispatch, not by the clock thread.
     * Only a token actually returned by poll() can be claimed, once.
     * Cancellation/owner teardown invalidate all unclaimed tokens.
     * A successful claim must still be followed by actor-generation,
     * heap-lease and execution-authority checks at guest dispatch.
     */
    bool claim_delivery(NativeTimerHandle handle) {
        std::lock_guard<std::mutex> lock(mutex_);
        return !closed_ && handle.domain == domain_ &&
               ready_.erase(handle.id) == 1;
    }

    /** Release a polled token when the target continuation was retired. */
    bool discard_delivery(NativeTimerHandle handle) {
        std::lock_guard<std::mutex> lock(mutex_);
        return !closed_ && handle.domain == domain_ &&
               ready_.erase(handle.id) == 1;
    }

    std::size_t outstanding() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return by_id_.size() + ready_.size();
    }

    std::size_t pending() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return by_id_.size();
    }

    void close() {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        by_id_.clear();
        by_deadline_.clear();
        ready_.clear();
    }

private:
    using Key = std::pair<std::uint64_t, std::uint64_t>;
    using DeadlineMap = std::map<Key, unsigned char>;

    static std::uint64_t next_domain() {
        static std::atomic<std::uint64_t> value{1};
        auto candidate = value.load(std::memory_order_relaxed);
        for (;;) {
            if (candidate == 0 ||
                candidate == std::numeric_limits<std::uint64_t>::max()) {
                throw std::overflow_error("timer owner domain exhausted");
            }
            if (value.compare_exchange_weak(candidate, candidate + 1,
                                            std::memory_order_relaxed)) {
                return candidate;
            }
        }
    }

    const std::size_t capacity_;
    const std::uint64_t domain_;
    mutable std::mutex mutex_;
    bool closed_ = false;
    std::uint64_t next_id_ = 1;
    DeadlineMap by_deadline_;
    std::map<std::uint64_t, DeadlineMap::iterator> by_id_;
    // Bounded delivery tickets retained until scheduler claim or discard.
    std::set<std::uint64_t> ready_;
};

}  // namespace oreslang::runtime
