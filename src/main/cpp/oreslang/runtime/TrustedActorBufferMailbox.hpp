#pragma once
#include "oreslang/runtime/TrustedActorBufferPool.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>
#include <variant>

namespace oreslang::runtime {

// HOST-ONLY, single-recipient, bounded DATA queue for trusted actors inside
// one tenant pool. Not source actor send lowering and not an untrusted sandbox.
// Caller identities MUST be authenticated by the real actor scheduler first.
class TrustedActorBufferMailbox final {
public:
    using Handle = TrustedActorBufferPool::Handle;
    static_assert(std::is_nothrow_move_assignable<Handle>::value,
                  "mailbox publication must not throw after ownership commit");
    static_assert(std::is_nothrow_move_constructible<Handle>::value,
                  "mailbox delivery must not allocate or throw");

    TrustedActorBufferMailbox(std::shared_ptr<TrustedActorBufferPool> pool,
                              TrustedBufferActor recipient, std::size_t capacity)
        : pool_(std::move(pool)), recipient_(recipient), entries_(capacity), serials_(capacity) {
        if (!pool_ || !recipient_.id || !recipient_.incarnation || !capacity)
            throw std::invalid_argument("mailbox requires a pool, recipient and slots");
    }
    TrustedActorBufferMailbox(const TrustedActorBufferMailbox&) = delete;
    TrustedActorBufferMailbox& operator=(const TrustedActorBufferMailbox&) = delete;
    ~TrustedActorBufferMailbox() { close(); }

    // Reserve a queue slot under the publication mutex, then move ownership.
    // There is no allocation or throwable publication action after take().
    // If quota, ownership, loan or close validation fails, the old handle
    // remains owned by the sender and nothing is enqueued.
    void send(const Handle& owned, TrustedBufferActor sender) { (void)send_with_receipt(owned,sender); }

    // Return the actual serial assigned under the publication lock.
    std::uint64_t send_with_receipt(const Handle& owned, TrustedBufferActor sender) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (closed_) throw std::logic_error("buffer mailbox closed");
        if (count_ == entries_.size()) throw std::logic_error("buffer mailbox full");
        if (last_serial_ == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("mailbox serial exhausted");
        Handle transferred = pool_->take(owned, sender, recipient_);
        entries_[tail_] = std::move(transferred); // noexcept
        serials_[tail_] = ++last_serial_;
        tail_ = (tail_ + 1) % entries_.size();
        ++count_;
        return last_serial_;
    }

    enum class PollStatus { OpenEmpty, Closed };
    using PollOutcome = std::variant<Handle, PollStatus>;

    // One atomic observation/dequeue. No separate pending()/receive() race.
    // Closed denotes closed ingress with no queued DATA, not handler completion.
    PollOutcome poll(TrustedBufferActor reader) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!(reader == recipient_)) throw std::logic_error("incorrect mailbox recipient");
        if (!count_) return closed_ ? PollStatus::Closed : PollStatus::OpenEmpty;
        Handle out = std::move(entries_[head_]); // noexcept
        head_ = (head_ + 1) % entries_.size();
        --count_;
        return out;
    }

    // Local serial is publication order, not a portable actor identity.
    // Only the authenticated, serialized host adapter may bind it to a trace.
    struct ReplayMessage {
        std::uint64_t serial;
        std::vector<std::uint8_t> frame;
        bool operator==(const ReplayMessage& other) const {
            return serial == other.serial && frame == other.frame;
        }
    };
    using ReplayHead = std::variant<ReplayMessage, PollStatus>;

    ReplayHead replay_head(TrustedBufferActor reader, std::size_t limit) const {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!(reader == recipient_)) throw std::logic_error("incorrect mailbox recipient");
        return replay_head_locked(limit);
    }

    // Compare under the publication lock before dequeue. A bounded snapshot
    // failure or mismatch leaves queue ownership and credits unchanged.
    // A returned handle still requires the existing receiver lease.
    std::optional<PollOutcome> replay_poll(TrustedBufferActor reader,
                                          const ReplayHead& expected,
                                          std::size_t limit) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!(reader == recipient_)) throw std::logic_error("incorrect mailbox recipient");
        if (!(replay_head_locked(limit) == expected)) return std::nullopt;
        if (!count_) return PollOutcome{closed_ ? PollStatus::Closed : PollStatus::OpenEmpty};
        Handle out = std::move(entries_[head_]);
        head_ = (head_ + 1) % entries_.size();
        --count_;
        return PollOutcome{std::move(out)};
    }

    // Preserve the existing throwing compatibility API.
    Handle receive(TrustedBufferActor reader) {
        auto result = poll(reader);
        if (auto* handle = std::get_if<Handle>(&result)) return std::move(*handle);
        if (std::get<PollStatus>(result) == PollStatus::Closed)
            throw std::logic_error("buffer mailbox closed");
        throw std::logic_error("buffer mailbox empty");
    }

    std::size_t pending() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return count_;
    }

    // Graceful ingress closure preserves committed DATA for subsequent polls.
    void close_graceful() noexcept {
        std::lock_guard<std::mutex> guard(mutex_);
        closed_ = true;
    }

    // Forced discard also works after graceful ingress closure. The returned
    // count is the number of queue records removed, not a completion receipt.
    std::size_t abort() noexcept {
        std::lock_guard<std::mutex> guard(mutex_);
        closed_ = true;
        const auto discarded = count_;
        while (count_) {
            Handle abandoned = std::move(entries_[head_]);
            head_ = (head_ + 1) % entries_.size();
            --count_;
            try { pool_->drop(abandoned, recipient_); }
            catch (...) { /* pool retirement already revoked ownership */ }
        }
        return discarded;
    }

    // Legacy terminal close and destructor retain forced-discard semantics.
    void close() noexcept { (void)abort(); }

private:
    ReplayHead replay_head_locked(std::size_t limit) const {
        if (!count_) return closed_ ? PollStatus::Closed : PollStatus::OpenEmpty;
        return ReplayMessage{serials_[head_],
            pool_->snapshot_bounded(entries_[head_], recipient_, limit)};
    }

    std::shared_ptr<TrustedActorBufferPool> pool_;
    const TrustedBufferActor recipient_;
    mutable std::mutex mutex_;
    std::vector<Handle> entries_;
    std::vector<std::uint64_t> serials_;
    std::uint64_t last_serial_ = 0;
    std::size_t head_ = 0;
    std::size_t tail_ = 0;
    std::size_t count_ = 0;
    bool closed_ = false;
};

} // namespace oreslang::runtime
