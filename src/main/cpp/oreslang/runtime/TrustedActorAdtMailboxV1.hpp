#pragma once
#include "oreslang/runtime/TrustedActorBufferMailbox.hpp"
#include "oreslang/runtime/NativeActorAdtDataWireV1.hpp"

// Typed host copy admission into the existing trusted ownership-moving pool.
// Sender and receiver identity must be authenticated by the scheduler.
// The adapter does not accept raw handles or expose queued handles.
namespace oreslang::runtime {
class TrustedActorAdtMailboxV1 final {
public:
    using Wire = oreslang::NativeActorAdtDataWireV1;
    using Value = Wire::Value;
    TrustedActorAdtMailboxV1(std::shared_ptr<TrustedActorBufferPool> pool,
                            TrustedBufferActor recipient, std::size_t slots)
        : pool_(std::move(pool)), mailbox_(pool_,recipient,checked_slots(slots)) {}
    void send(TrustedBufferActor sender,const Value& value) { (void)send_with_receipt(sender,value); }
    std::uint64_t send_with_receipt(TrustedBufferActor sender,const Value& value) {
        const auto frame=Wire::encode(value);
        auto h=pool_->allocate(sender,frame.size());
        try {
            for(std::size_t i=0;i<frame.size();++i) pool_->write(h,sender,i,frame[i]);
            return mailbox_.send_with_receipt(h,sender);
        } catch (...) {
            // Failed mailbox admission leaves the allocation sender-owned.
            // Pool retirement may already have reclaimed it.
            try { pool_->drop(h,sender); } catch (...) {}
            throw;
        }
    }
    using PollStatus = TrustedActorBufferMailbox::PollStatus;
    using PollOutcome = std::variant<Value, PollStatus>;

    PollOutcome poll(TrustedBufferActor receiver) {
        auto result=mailbox_.poll(receiver);
        if (auto* status=std::get_if<PollStatus>(&result)) return *status;
        return decode_consumed(std::get<TrustedActorBufferMailbox::Handle>(result),receiver);
    }
    struct ReplayMessage {
        std::uint64_t serial;
        Value value;
        bool operator==(const ReplayMessage& other) const {
            return serial == other.serial && value == other.value;
        }
    };
    using ReplayHead = std::variant<ReplayMessage, PollStatus>;

    ReplayHead replay_head(TrustedBufferActor receiver) const {
        auto head = mailbox_.replay_head(receiver, Wire::max_wire_bytes);
        if (auto* status = std::get_if<PollStatus>(&head)) return *status;
        const auto& message = std::get<TrustedActorBufferMailbox::ReplayMessage>(head);
        return ReplayMessage{message.serial, Wire::decode(message.frame)};
    }

    std::optional<PollOutcome> replay_poll(TrustedBufferActor receiver,
                                           const ReplayHead& expected) {
        TrustedActorBufferMailbox::ReplayHead raw;
        if (auto* status = std::get_if<PollStatus>(&expected)) {
            raw = *status;
        } else {
            const auto& message = std::get<ReplayMessage>(expected);
            raw = TrustedActorBufferMailbox::ReplayMessage{
                message.serial, Wire::encode(message.value)};
        }
        auto result = mailbox_.replay_poll(receiver, raw, Wire::max_wire_bytes);
        if (!result) return std::nullopt;
        if (auto* status = std::get_if<PollStatus>(&*result)) return PollOutcome{*status};
        // As in ordinary poll, failure after successful dequeue is terminal
        // consumption, not authorization to retry the same physical operation.
        return PollOutcome{decode_consumed(
            std::get<TrustedActorBufferMailbox::Handle>(*result), receiver)};
    }
    Value receive(TrustedBufferActor receiver) {
        return decode_consumed(mailbox_.receive(receiver),receiver);
    }
    std::size_t pending() const { return mailbox_.pending(); }
    void close_graceful() noexcept { mailbox_.close_graceful(); }
    std::size_t abort() noexcept { return mailbox_.abort(); }
    void close() noexcept { mailbox_.close(); }
private:
    Value decode_consumed(const TrustedActorBufferMailbox::Handle& h, TrustedBufferActor receiver) {
        try {
            auto frame=pool_->snapshot_bounded(h,receiver,Wire::max_wire_bytes);
            auto value=Wire::decode(frame);
            pool_->drop(h,receiver);
            return value;
        } catch (...) {
            // This is terminal consumption, not retry on decode/allocation failure.
            try { pool_->drop(h,receiver); } catch (...) {}
            throw;
        }
    }
    static std::size_t checked_slots(std::size_t n) {
        if(n==0||n>4096)throw std::invalid_argument("ADT mailbox slot budget");
        return n;
    }
    std::shared_ptr<TrustedActorBufferPool> pool_;
    TrustedActorBufferMailbox mailbox_;
};
}
