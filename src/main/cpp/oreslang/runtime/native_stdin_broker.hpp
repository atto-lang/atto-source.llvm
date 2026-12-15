#pragma once
#include "native_stdin_framer.hpp"
#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>

namespace atto::io {
// Serialized trusted owner lane. The transport must return each issued chunk
// ticket once and keep this broker alive until revoke + quiescent. No OS call,
// scheduler, or guest authority is embedded here. Empty chunks are errors;
// null means EOF. A physical record ticket can span several transport reads.
template<class Host> class NativeStdinBroker final {
public:
    using Lease = typename Host::Lease;
    using Status = typename Host::Status;
    enum class Action { Idle, ReadChunk, Published };
    struct Drive { Action action; std::uint64_t ticket = 0; };
    enum class Completion { Accepted, Stale };
private:
    inline static std::atomic<std::uint64_t> next_{1};
    static std::uint64_t issue() noexcept {
        auto n = next_.load(std::memory_order_relaxed);
        for (;;) {
            if (n == std::numeric_limits<std::uint64_t>::max()) return 0;
            if (next_.compare_exchange_weak(n,n+1,std::memory_order_relaxed)) return n;
        }
    }
    static std::size_t checked(std::size_t n) {
        if (!n || n>65536) throw std::invalid_argument("stdin chunk quota");
        return n;
    }
    Host host_;
    std::optional<NativeStdinFramer> frame_;
    std::vector<char> tail_;
    std::size_t pos_=0, end_=0;
    std::optional<typename Host::Physical> physical_;
    std::uint64_t chunk_=0;
    bool eof_=false, revoked_=false;
    void clear_tail() noexcept {
        std::fill_n(tail_.begin(),end_,char{0}); pos_=end_=0;
    }
    void finish_record(std::optional<std::string_view> record, bool failed=false) noexcept {
        // Only the broker holds the physical ticket; it cannot be stale here.
        host_.complete(*physical_,record,failed); physical_.reset();
    }
    Drive publish(NativeStdinFramer::Status s) noexcept {
        using F=NativeStdinFramer::Status;
        if (s==F::Record) {
            finish_record(frame_->record()); frame_->acknowledge();
            // Invalid UTF-8 is terminal. Do not retain undeliverable input.
            if (!host_.accounting().staged) { clear_tail(); frame_.reset(); }
        } else if (s==F::Eof) finish_record(std::nullopt);
        else { clear_tail(); finish_record(std::nullopt,true); frame_.reset(); }
        return {Action::Published};
    }
public:
    explicit NativeStdinBroker(std::size_t record_limit=65536,std::size_t chunk_limit=65536)
      :host_(record_limit),frame_(std::in_place,record_limit),tail_(checked(chunk_limit)){}
    NativeStdinBroker(const NativeStdinBroker&)=delete;
    NativeStdinBroker& operator=(const NativeStdinBroker&)=delete;
    auto claim(typename Host::Kind k) { return host_.claim(k); }
    auto request(Lease l) { return host_.request(l); }
    auto reserve(Lease l) { return host_.reserve(l); }
    auto poll(Lease l) { return host_.poll(l); }
    bool cancel(Lease l) noexcept { return host_.cancel(l); }
    bool cancel_pending(Lease l) noexcept {return host_.cancel_pending(l);}
    bool ready(Lease l) const noexcept {return host_.ready(l);}
    auto accounting() const noexcept { return host_.accounting(); }
    std::size_t retained_bytes() const noexcept { return end_-pos_; }
    bool quiescent() const noexcept { return host_.quiescent() && !chunk_; }
    Drive drive() noexcept {
        if (revoked_ || chunk_ || !host_.accounting().pending) return {Action::Idle};
        if (!physical_) {
            auto [s,p]=host_.start();
            if (s==Status::IdentityExhausted) {
                clear_tail();frame_.reset();return {Action::Published};
            }
            if (s!=Status::Ok) return {Action::Idle};
            physical_=p;
        }
        using F=NativeStdinFramer::Status;
        if (pos_<end_) {
            auto step=frame_->feed(std::string_view(tail_.data()+pos_,end_-pos_));
            std::fill_n(tail_.begin()+pos_,step.consumed,char{0}); pos_+=step.consumed;
            if (pos_==end_) clear_tail();
            if (step.status!=F::NeedInput) return publish(step.status);
        }
        if (eof_) return publish(frame_->finish());
        chunk_=issue();
        if (!chunk_) return publish(F::Quota);
        return {Action::ReadChunk,chunk_};
    }
    Completion complete_chunk(std::uint64_t ticket,std::optional<std::string_view> bytes,bool failed=false) noexcept {
        if (!chunk_ || chunk_!=ticket) return Completion::Stale;
        chunk_=0;
        if (revoked_) { finish_record(std::nullopt,true); return Completion::Accepted; }
        if (failed || (bytes && (bytes->empty() || bytes->size()>tail_.size()))) {
            publish(NativeStdinFramer::Status::Quota); return Completion::Accepted;
        }
        if (!bytes) eof_=true;
        else { std::copy(bytes->begin(),bytes->end(),tail_.begin()); pos_=0;end_=bytes->size(); }
        return Completion::Accepted;
    }
    void revoke() noexcept {
        revoked_=true; host_.revoke(); clear_tail(); frame_.reset();
        if (physical_ && !chunk_) finish_record(std::nullopt,true);
    }
};

// Serialized one-shot read gate. Scheduler authenticates carrier retirement;
// dispatch is tried on retirement and every accepted transport completion or
// Published drive (a failed transport can settle without a Published drive).
template<class Host> class NativeStdinReadContinuation final {
    using Broker=NativeStdinBroker<Host>;
public:
    using Lease=typename Host::Lease;
    using Status=typename Host::Status;
    using Read=typename Host::Read;
    struct Begin { Read result; Lease token{}; };
private:
    Broker broker_;
    Lease wait_{};
    bool retired_=false, abandoned_=false;
    void clear() noexcept { wait_={};retired_=abandoned_=false; }
    bool owns(Lease l) const noexcept { return wait_.id && wait_.id==l.id; }
public:
    explicit NativeStdinReadContinuation(std::size_t record=65536,std::size_t chunk=65536):broker_(record,chunk){}
    Begin begin() {
        if(wait_.id)return {{Status::ReadBusy},{}};
        auto claim=broker_.claim(Host::Kind::Read);
        if(claim.status!=Status::Ok)return {{claim.status},{}};
        auto result=broker_.request(claim.token);
        if(result.status==Status::Pending){wait_=claim.token;return {std::move(result),wait_};}
        return {std::move(result),{}};
    }
    bool retire(Lease l) noexcept {
        if(!owns(l)||retired_)return false;
        retired_=true;if(abandoned_)clear();return true;
    }
    bool abandon(Lease l) noexcept {
        if(!owns(l)||abandoned_||!broker_.cancel(l))return false;
        abandoned_=true;if(retired_)clear();return true;
    }
    // Level-triggered, non-consuming wake. Recheck after any owner event.
    std::optional<Lease> wake_token() const noexcept {
        if(wait_.id&&retired_&&!abandoned_&&broker_.ready(wait_))return wait_;
        return std::nullopt;
    }
    Read dispatch(Lease l) {
        if(!owns(l)||abandoned_)return {Status::StaleLease};
        if(!retired_)return {Status::Pending};
        auto result=broker_.poll(l);
        if(result.status!=Status::Pending)clear();
        return result;
    }
    auto drive() noexcept {return broker_.drive();}
    auto complete_chunk(std::uint64_t ticket,std::optional<std::string_view> bytes,bool failed=false) noexcept {
        return broker_.complete_chunk(ticket,bytes,failed);
    }
    void revoke() noexcept {
        broker_.revoke();if(wait_.id){abandoned_=true;if(retired_)clear();}
    }
    bool quiescent() const noexcept {return !wait_.id&&broker_.quiescent();}
};

// Persistent stream lease, distinct nonwrapping demand identity. Serialized
// owner lane only: caller authenticates carrier retirement, not readiness hints.
template<class Host> class NativeStdinStreamContinuation final {
    using Broker=NativeStdinBroker<Host>;
public:
    using Lease=typename Host::Lease;
    using Status=typename Host::Status;
    using Read=typename Host::Read;
    struct Op { std::uint64_t id{}; friend constexpr bool operator==(Op a,Op b) noexcept {return a.id==b.id;} friend constexpr bool operator!=(Op a,Op b) noexcept {return !(a==b);} };
    struct Next { Read result; Op token{}; };
private:
    inline static std::atomic<std::uint64_t> next_{1};
    static Op issue() noexcept {
        auto n=next_.load(std::memory_order_relaxed);
        for (;;) {
            if(n==std::numeric_limits<std::uint64_t>::max())return {};
            if(next_.compare_exchange_weak(n,n+1,std::memory_order_relaxed))return {n};
        }
    }
    Broker broker_;
    Lease stream_{};
    Op wait_{};
    bool retired_=false,abandoned_=false,held_=false,one_shot_=false;
    bool owns(Op op) const noexcept {return wait_.id&&wait_==op;}
    void clear() noexcept {wait_={};retired_=abandoned_=held_=one_shot_=false;}
public:
    explicit NativeStdinStreamContinuation(std::size_t record=65536,std::size_t chunk=65536):broker_(record,chunk){}
    auto open() {
        if(wait_.id)return typename Host::Claim{Status::ReadBusy};
        auto c=broker_.claim(Host::Kind::Stream);
        if(c.status==Status::Ok)stream_=c.token;
        return c;
    }
    // One descriptor owner for both modes. One-shot admission is always held
    // until authenticated retirement/dispatch; reserve_read also permits select.
    Next begin_read() {return admit_read(false);}
    Next reserve_read() {return admit_read(true);}
    Next next(Lease lease) {return admit(lease,false);}
    // Select must not consume an immediately ready outcome before winning.
    Next reserve_next(Lease lease) {return admit(lease,true);}
private:
    Next admit_read(bool held) {
        if(wait_.id)return {{Status::ReadBusy},{}};
        if(stream_.id)return {{Status::ConsumerBusy},{}};
        const auto op=issue();
        if(!op.id)return {{Status::IdentityExhausted},{}};
        auto c=broker_.claim(Host::Kind::Read);
        if(c.status!=Status::Ok)return {{c.status},{}};
        auto r=broker_.reserve(c.token);
        if(r.status!=Status::Pending){broker_.cancel(c.token);return {std::move(r),{}};}
        stream_=c.token;wait_=op;held_=held;one_shot_=true;
        return {std::move(r),op};
    }
    Next admit(Lease lease,bool held) {
        if(one_shot_||!stream_.id||lease.id!=stream_.id)return {{Status::StaleLease},{}};
        if(wait_.id)return {{Status::ReadBusy},{}};
        const auto op=issue();
        if(!op.id)return {{Status::IdentityExhausted},{}};
        auto result=held?broker_.reserve(lease):broker_.request(lease);
        if(result.status==Status::Pending){wait_=op;held_=held;return {std::move(result),op};}
        if(result.status!=Status::Record)stream_={};
        return {std::move(result),{}};
    }
public:
    // Trusted single owner lane, no callbacks or external effects between
    // preflight, winner dispatch and loser abandonment. Caller chooses arm;
    // this is not a scheduling/fairness policy. Allocation failure before
    // winner consumption leaves both reservations intact.
    struct Arm { NativeStdinStreamContinuation* gate; Op op; };
    // Bounded trusted owner-lane selection; validate the entire set before
    // consuming any outcome. No allocation in the coordinator itself.
    static Read commit_many(const Arm* arms,std::size_t count,std::size_t winner) {
        if(!arms||count<2||count>64||winner>=count)return {Status::StaleLease};
        for(std::size_t i=0;i<count;++i){
            auto* g=arms[i].gate;
            if(!g||!g->owns(arms[i].op)||!g->held_||g->abandoned_)return {Status::StaleLease};
            for(std::size_t j=0;j<i;++j)if(g==arms[j].gate)return {Status::StaleLease};
        }
        auto& w=arms[winner];
        if(w.gate->wake_token()!=w.op)return {Status::Pending};
        auto result=w.gate->dispatch(w.op);
        for(std::size_t i=0;i<count;++i)if(i!=winner&&!arms[i].gate->abandon(arms[i].op))std::terminate();
        return result;
    }
    static Read commit_pair(NativeStdinStreamContinuation& winner,Op w,
                            NativeStdinStreamContinuation& loser,Op l) {
        const Arm arms[]={{&winner,w},{&loser,l}};
        return commit_many(arms,2,0);
    }
    bool retire(Op op) noexcept {
        if(!owns(op)||retired_)return false;
        retired_=true;if(abandoned_)clear();return true;
    }
    std::optional<Op> wake_token() const noexcept {
        if(wait_.id&&retired_&&!abandoned_&&broker_.ready(stream_))return wait_;
        return std::nullopt;
    }
    Read dispatch(Op op) {
        if(!owns(op)||abandoned_)return {Status::StaleLease};
        if(!retired_)return {Status::Pending};
        auto r=broker_.poll(stream_);
        if(r.status!=Status::Pending){if(one_shot_||r.status!=Status::Record)stream_={};clear();}
        return r;
    }
    // A losing select arm abandons only this operation. The carrier still
    // owns its slot until retirement and the descriptor retains input.
    bool abandon(Op op) noexcept {
        if(!owns(op)||abandoned_)return false;
        if(one_shot_){if(!broker_.cancel(stream_))return false;stream_={};}
        else if(!broker_.cancel_pending(stream_))return false;
        abandoned_=true;if(retired_)clear();return true;
    }
    bool close(Lease lease) noexcept {
        if(one_shot_||!stream_.id||stream_.id!=lease.id||!broker_.cancel(lease))return false;
        stream_={};if(wait_.id){abandoned_=true;if(retired_)clear();}return true;
    }
    auto drive() noexcept {return broker_.drive();}
    auto complete_chunk(std::uint64_t ticket,std::optional<std::string_view> bytes,bool failed=false) noexcept {
        return broker_.complete_chunk(ticket,bytes,failed);
    }
    void revoke() noexcept {broker_.revoke();stream_={};if(wait_.id){abandoned_=true;if(retired_)clear();}}
    bool quiescent() const noexcept {return !wait_.id&&broker_.quiescent();}
#ifdef ATTO_STDIN_EXHAUSTION_PROBE
    static void exhaust_ops_for_probe() noexcept {next_.store(std::numeric_limits<std::uint64_t>::max(),std::memory_order_relaxed);}
#endif
};
}
