#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace oreslang::runtime {
// Trusted serialized descriptor owner. No guest authority, OS framing or scheduler ABI.
// Fixed staging capacity allocated at construction; physical tickets survive cancellation.
class NativeStdinLease final {
public:
    enum class Kind { Read, Stream };
    enum class Status { Ok, Pending, Record, Eof, ConsumerBusy, ReadBusy, StaleLease,
                        StalePhysical, Revoked, InvalidRecord, SourceFailure, IdentityExhausted };
    struct Lease { std::uint64_t id{}; };
    struct Physical { std::uint64_t id{}; };
    struct Claim { Status status; Lease token{}; };
    struct Read { Status status; std::string record{}; };
    struct Accounting { bool lease, pending, physical, staged; std::size_t staged_bytes; };
private:
    inline static std::atomic<std::uint64_t> ids{1};
    static std::uint64_t issue() noexcept {
        auto n=ids.load(std::memory_order_relaxed);
        for (;;) {
            if(n==std::numeric_limits<std::uint64_t>::max())return 0;
            if(ids.compare_exchange_weak(n,n+1,std::memory_order_relaxed))return n;
        }
    }
    static std::size_t checked_limit(std::size_t n) {
        if(n==0||n>65536)throw std::invalid_argument("stdin record quota");
        return n;
    }
    static bool valid_utf8(std::string_view s) noexcept {
        std::size_t i=0;
        while(i<s.size()){
            auto a=static_cast<unsigned char>(s[i++]);
            if(a<0x80)continue;
            unsigned n=0,lo=0x80,hi=0xbf;
            if(a>=0xc2&&a<=0xdf)n=1;
            else if(a>=0xe0&&a<=0xef){n=2;if(a==0xe0)lo=0xa0;if(a==0xed)hi=0x9f;}
            else if(a>=0xf0&&a<=0xf4){n=3;if(a==0xf0)lo=0x90;if(a==0xf4)hi=0x8f;}
            else return false;
            if(n>s.size()-i)return false;
            auto b=static_cast<unsigned char>(s[i++]);
            if(b<lo||b>hi)return false;
            for(unsigned j=1;j<n;++j){b=static_cast<unsigned char>(s[i++]);if(b<0x80||b>0xbf)return false;}
        }
        return true;
    }
    std::vector<char> buffer_;
    std::optional<std::size_t> staged_;
    std::uint64_t lease_=0,physical_=0;
    Kind kind_=Kind::Read;
    bool pending_=false,eof_=false,revoked_=false;
    Status failure_=Status::Ok;
    bool owns(Lease l) const noexcept {return lease_!=0&&l.id==lease_;}
    void clear_staged() noexcept {
        if(staged_)std::fill_n(buffer_.begin(),*staged_,char{0});
        staged_.reset();
    }
    void delivered(bool terminal) noexcept {
        pending_=false;
        if(terminal||kind_==Kind::Read)lease_=0;
    }
public:
    explicit NativeStdinLease(std::size_t max_bytes=65536):buffer_(checked_limit(max_bytes)){}
#ifdef ATTO_STDIN_EXHAUSTION_PROBE
    // Standalone probe only, irreversible and never resets the allocator.
    static void exhaust_ids_for_probe() noexcept {
        ids.store(std::numeric_limits<std::uint64_t>::max(),std::memory_order_relaxed);
    }
#endif
    NativeStdinLease(const NativeStdinLease&)=delete;
    NativeStdinLease& operator=(const NativeStdinLease&)=delete;
    NativeStdinLease(NativeStdinLease&&)=delete;
    NativeStdinLease& operator=(NativeStdinLease&&)=delete;
    Accounting accounting() const noexcept {return {lease_!=0,pending_,physical_!=0,staged_.has_value(),staged_.value_or(0)};}
    // Non-consuming exact-demand readiness, including sticky terminal outcomes.
    bool ready(Lease l) const noexcept {return owns(l)&&pending_&&(staged_.has_value()||eof_||failure_!=Status::Ok);}
    Claim claim(Kind kind) noexcept {
        if(revoked_)return {Status::Revoked};
        if(lease_)return {Status::ConsumerBusy};
        const auto id=issue();
        if(!id)return {Status::IdentityExhausted};
        lease_=id;kind_=kind;return {Status::Ok,{id}};
    }
    // Reservation is non-consuming even when an outcome is already staged.
    Read reserve(Lease l){
        if(!owns(l))return {Status::StaleLease};
        if(pending_)return {Status::ReadBusy};
        pending_=true;return {Status::Pending};
    }
    Read request(Lease l){
        auto r=reserve(l);
        return r.status==Status::Pending?poll(l):std::move(r);
    }
    Read poll(Lease l){
        if(!owns(l))return {Status::StaleLease};
        if(!pending_)return {Status::ReadBusy};
        if(staged_){
            // Allocate the returned record before changing ownership. If allocation
            // throws, the staged record and pending reservation remain intact.
            std::string result(buffer_.data(),*staged_);
            clear_staged();delivered(false);return {Status::Record,std::move(result)};
        }
        if(failure_!=Status::Ok){delivered(true);return {failure_};}
        if(eof_){delivered(true);return {Status::Eof};}
        return {Status::Pending};
    }
    // Pending means no ticket was started; exhausted IDs are a checked error.
    std::pair<Status,Physical> start() noexcept {
        if(revoked_||!pending_||physical_||staged_||eof_||failure_!=Status::Ok)return {Status::Pending,{}};
        const auto id=issue();
        if(!id){failure_=Status::IdentityExhausted;return {failure_,{}};}
        physical_=id;return {Status::Ok,{id}};
    }
    // A missing record means EOF; a failed provider may not publish payload.
    Status complete(Physical p,std::optional<std::string_view> record,bool failed=false) noexcept {
        if(!physical_||p.id!=physical_)return Status::StalePhysical;
        physical_=0;
        if(revoked_)return Status::Ok;
        if(failed){failure_=Status::SourceFailure;return Status::Ok;}
        if(!record){eof_=true;return Status::Ok;}
        if(record->size()>buffer_.size()||!valid_utf8(*record)){failure_=Status::InvalidRecord;return Status::Ok;}
        std::copy(record->begin(),record->end(),buffer_.begin());staged_=record->size();
        return Status::Ok;
    }
    // Cancel one stream demand, not the stream lease or physical ticket.
    bool cancel_pending(Lease l) noexcept {
        if(!owns(l)||kind_!=Kind::Stream||!pending_)return false;
        pending_=false;return true;
    }
    bool cancel(Lease l) noexcept {
        if(!owns(l))return false;
        lease_=0;pending_=false;return true;
    }
    void revoke() noexcept {revoked_=true;lease_=0;pending_=false;clear_staged();}
    bool quiescent() const noexcept {return revoked_&&!physical_;}
};
}
