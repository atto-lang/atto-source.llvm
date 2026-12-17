#pragma once
#include "oreslang/runtime/BoundedActorPort.hpp"
#include "oreslang/runtime/ProtocolSessionLedgerV1.hpp"
#include <algorithm>
#include <deque>
#include <exception>
#include <span>
#include <typeindex>
#include <utility>

namespace oreslang::runtime {
// Trusted host composition, not source protocol lowering. The private ledger
// and mailbox have one outer serialization gate; callbacks run outside it.
// Callers must join dispatch before destroying this object, and must not
// retain the borrowed message span or launch unfenced external access.
class ProtocolMailboxV1 final {
public:
    using Ledger=ProtocolSessionLedgerV1;
    using H=Ledger::H;
    using P=Ledger::P;
    using Cancellation=Ledger::Cancellation;
    enum class Admission { admitted, invalid, not_admitted, closed };
    struct Submission { Admission status; P pending; };
    enum class Dispatch { delivered, cancelled, reply_rejected, idle, busy, closed };
    struct Outcome { Dispatch status; H successor; };
    ProtocolMailboxV1(std::uint64_t actor, std::size_t messages, std::size_t bytes,
                      std::string initial, std::string terminal,
                      std::size_t sessions, std::uint64_t limit,
                      const std::vector<Ledger::Rule>& rules)
        : ledger_(std::move(initial),std::move(terminal),sessions,limit,rules),
          mailbox_(checked_messages(actor,messages,bytes),bytes) {}
    H open() {
        std::lock_guard lock(gate_);
        return stopped_ ? H{} : ledger_.open();
    }
    bool complete(const H& h) {
        std::lock_guard lock(gate_);
        return !stopped_ && ledger_.complete(h);
    }
    bool abort(const H& h) {
        std::lock_guard lock(gate_);
        return !stopped_ && ledger_.abort(h);
    }
    Submission submit(const H& h, const std::string& request,
                      std::span<const std::uint8_t> payload) {
        std::lock_guard lock(gate_);
        if(stopped_) return {Admission::closed,{}};
        auto p=ledger_.prepare(h,request);
        if(!p) return {Admission::invalid,{}};
        // Reserve FIFO metadata first. Neither side is externally observable
        // until the outer gate exits. Failed sends consume the prepared
        // session (not admitted), never refund its issued identity.
        try {
            queued_.push_back({p,false});
            try {
                // The native port requires a positive charge even for empty DATA.
                // Own the byte copy before publication; no user-defined move hook.
                std::unique_ptr<std::vector<std::uint8_t>> frame;
                bool offered=false;
                if(payload.size()<=max_message_bytes) {
                    frame=payload.empty() ? std::make_unique<std::vector<std::uint8_t>>() :
                        std::make_unique<std::vector<std::uint8_t>>(payload.begin(),payload.end());
                    offered=mailbox_.offer_owned(frame,std::max(std::size_t{1},payload.size()));
                }
                if(!offered) {
                    queued_.pop_back();
                    if(ledger_.cancel_outcome(p)!=Cancellation::not_admitted) std::terminate();
                    return {Admission::not_admitted,{}};
                }
            } catch(...) {
                queued_.pop_back();
                throw;
            }
        } catch(...) {
            if(ledger_.cancel_outcome(p)!=Cancellation::not_admitted) std::terminate();
            throw;
        }
        if(!ledger_.admit(p)) std::terminate(); // private ledger, exact prepared P
        return {Admission::admitted,std::move(p)};
    }
    Cancellation cancel(const P& p) {
        std::lock_guard lock(gate_);
        if(!p) return Cancellation::rejected;
        if(active_==p && !active_cancelled_) {
            auto c=ledger_.cancel_outcome(p);
            if(c==Cancellation::rejected) std::terminate();
            active_cancelled_=true;
            return c;
        }
        for(auto& entry:queued_) if(entry.pending==p && !entry.cancelled) {
            auto c=ledger_.cancel_outcome(p);
            if(c==Cancellation::rejected) std::terminate();
            entry.cancelled=true;
            return c;
        }
        return Cancellation::rejected;
    }
    // STOP invalidates queued logical operations and discards their bytes.
    // An already acquired handler remains physically charged until it exits.
    void stop() {
        std::lock_guard lock(gate_);
        if(stopped_) return;
        stopped_=true;
        for(auto& entry:queued_) if(!entry.cancelled) {
            if(ledger_.cancel_outcome(entry.pending)==Cancellation::rejected) std::terminate();
        }
        const auto count=queued_.size();
        for(std::size_t i=0;i<count;++i) {
            auto receipt=mailbox_.try_receive();
            if(!receipt || !receipt->acknowledge_released()) std::terminate();
        }
        queued_.clear();
        if(active_ && !active_cancelled_) {
            if(ledger_.cancel_outcome(active_)==Cancellation::rejected) std::terminate();
            active_cancelled_=true;
        }
        // Permanently sealed by the outer gate: invalidate even unused owned
        // handles without exposing a fresh ledger generation to callers.
        (void)ledger_.restart();
        if(!active_) mailbox_.close();
    }
    bool ready_for_physical_retirement() const {
        std::lock_guard lock(gate_);
        return stopped_ && !active_ && queued_.empty() && mailbox_.used_frames()==0 && mailbox_.pending_prepares()==0;
    }
    std::size_t outstanding_deliveries() const {
        std::lock_guard lock(gate_);
        return active_ ? 1 : 0;
    }
    // Single-flight host dispatch. The callback returns the trusted observed
    // reply type only after its actual operation returns. This is not an
    // atomic transaction over arbitrary actor state or external side effects.
    template<class Handler> Outcome dispatch_one(Handler&& handler) {
        std::unique_lock lock(gate_);
        if(active_) return {Dispatch::busy,{}};
        if(stopped_) return {Dispatch::closed,{}};
        if(queued_.empty()) return {Dispatch::idle,{}};
        auto receipt=mailbox_.try_receive();
        if(!receipt) std::terminate();
        auto entry=std::move(queued_.front());
        queued_.pop_front();
        if(entry.cancelled) {
            if(!receipt->acknowledge_released()) std::terminate();
            return {Dispatch::cancelled,{}};
        }
        active_=entry.pending;
        active_cancelled_=false;
        lock.unlock();
        std::type_index type=typeid(void);
        std::exception_ptr fault;
        try {
            type=std::forward<Handler>(handler)(std::span<const std::uint8_t>(receipt->value()));
        } catch(...) { fault=std::current_exception(); }
        lock.lock();
        Outcome result{Dispatch::cancelled,{}};
        if(!active_cancelled_) {
            if(fault) {
                if(ledger_.cancel_outcome(active_)==Cancellation::rejected) std::terminate();
            } else {
                if(!ledger_.commit(active_)) std::terminate();
                try {
                    result.successor=ledger_.reply(active_,type);
                    if(result.successor) result.status=Dispatch::delivered;
                    else {
                        if(ledger_.cancel_outcome(active_)!=Cancellation::committed) std::terminate();
                        result.status=Dispatch::reply_rejected;
                    }
                } catch(...) {
                    if(ledger_.cancel_outcome(active_)!=Cancellation::committed) std::terminate();
                    fault=std::current_exception();
                }
            }
        }
        // Callback locals have unwound. Publish no physical retirement or
        // successor to callers until the actual mailbox allocation is released.
        if(!receipt->acknowledge_released()) std::terminate();
        active_.reset();
        active_cancelled_=false;
        if(stopped_) mailbox_.close();
        lock.unlock();
        if(fault) std::rethrow_exception(fault);
        return result;
    }
private:
    struct Entry { P pending; bool cancelled; };
    mutable std::mutex gate_;
    Ledger ledger_;
    static constexpr std::size_t max_message_bytes=1024*1024;
    static std::size_t checked_messages(std::uint64_t actor,std::size_t messages,std::size_t bytes) {
        if(!actor||!messages||messages>4096||!bytes||bytes>16*max_message_bytes)
            throw std::invalid_argument("invalid protocol mailbox bounds");
        return messages;
    }
    BoundedActorPort<std::vector<std::uint8_t>> mailbox_;
    std::deque<Entry> queued_;
    P active_;
    bool active_cancelled_=false, stopped_=false;
};
} // namespace oreslang::runtime
