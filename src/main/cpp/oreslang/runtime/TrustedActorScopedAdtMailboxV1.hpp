#pragma once
#include "oreslang/runtime/TrustedActorAdtMailboxV1.hpp"
#include <set>
#include <tuple>

// Trusted-host adapter only. The scheduler must authenticate actor identity and
// allocate a non-reused receiver incarnation. One mailbox per receiver scope.
namespace oreslang::runtime {
class TrustedActorScopedAdtMailboxV1 final {
public:
    using Box = TrustedActorAdtMailboxV1;
    using Value = Box::Value;
    using Status = Box::PollStatus;
    using Outcome = Box::PollOutcome;
    struct Id {
        std::uint64_t sender, sender_incarnation, sequence, receiver, receiver_incarnation;
        auto fields() const noexcept {
            return std::tie(sender,sender_incarnation,sequence,receiver,receiver_incarnation);
        }
        bool operator==(const Id& o) const noexcept { return fields()==o.fields(); }
        bool operator<(const Id& o) const noexcept { return fields()<o.fields(); }
    };
    struct Message {
        Id id;
        Value value;
        bool operator==(const Message& o) const { return id==o.id && value==o.value; }
    };
    using Head = std::variant<Message,Status>;
    TrustedActorScopedAdtMailboxV1(std::shared_ptr<TrustedActorBufferPool> pool,
            TrustedBufferActor receiver, std::size_t slots, std::size_t budget)
        : inner_(std::move(pool),receiver,slots), receiver_(receiver), budget_(budget) {
        if(!budget || budget>65536) throw std::invalid_argument("identity budget");
        live_.reserve(slots);
    }
    void send(const Id& id,const Value& value) {
        std::lock_guard<std::mutex> lock(mutex_);
        if(!id.sender || !id.sender_incarnation || !id.sequence ||
           id.receiver!=receiver_.id || id.receiver_incarnation!=receiver_.incarnation ||
           seen_.count(id)) throw std::logic_error("identity");
        if(seen_.size()>=budget_) throw std::logic_error("identity budget");
        if(live_.size()==live_.capacity()) throw std::logic_error("mailbox full");
        auto inserted=seen_.insert(id);
        try {
            const auto serial=inner_.send_with_receipt({id.sender,id.sender_incarnation},value);
            // No allocation after native ownership/publication commit.
            live_.push_back({serial,id});
        } catch (...) {
            seen_.erase(inserted.first);
            throw;
        }
    }
    Head replay_head(TrustedBufferActor reader) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return translate(inner_.replay_head(reader));
    }
    std::optional<Outcome> replay_poll(TrustedBufferActor reader,const Head& expected) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto raw=inner_.replay_head(reader);
        if(!(translate(raw)==expected)) return std::nullopt;
        try {
            auto result=inner_.replay_poll(reader,raw);
            if(!result) return std::nullopt;
            if(std::holds_alternative<Box::ReplayMessage>(raw)) live_.erase(live_.begin());
            return result;
        } catch (...) {
            // Inner decode may fail after physical dequeue: fail closed rather
            // than retain an ambiguous mapping or authorize a second delivery.
            inner_.abort(); live_.clear(); throw;
        }
    }
    std::size_t pending() const {
        std::lock_guard<std::mutex> lock(mutex_); return inner_.pending();
    }
    void close_graceful() {
        std::lock_guard<std::mutex> lock(mutex_); inner_.close_graceful();
    }
    std::size_t abort() {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto n=inner_.abort(); live_.clear(); return n;
    }
private:
    struct Entry { std::uint64_t serial; Id id; };
    static_assert(std::is_nothrow_move_constructible<Entry>::value,"publication must not throw");
    static_assert(std::is_nothrow_move_assignable<Entry>::value,"retirement must not throw");
    Head translate(const Box::ReplayHead& raw) const {
        if(auto status=std::get_if<Status>(&raw)) {
            if(!live_.empty()) throw std::logic_error("mapping mismatch");
            return *status;
        }
        const auto& m=std::get<Box::ReplayMessage>(raw);
        if(live_.empty()||live_.front().serial!=m.serial) throw std::logic_error("mapping mismatch");
        return Message{live_.front().id,m.value};
    }
    Box inner_;
    const TrustedBufferActor receiver_;
    const std::size_t budget_;
    mutable std::mutex mutex_;
    std::set<Id> seen_;
    std::vector<Entry> live_;
};
}
