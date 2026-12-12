#pragma once
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace oreslang::runtime {
// Standalone host reference. Construct on owner, retain until callers exit.
// Fixed storage, O(1) reservation/release after construction; mutex may block.
// GenerationLimit permits bounded exhaustion tests; production default is u64 max.
template<std::size_t N, std::uint64_t GenerationLimit=std::numeric_limits<std::uint64_t>::max()> class OwnerCompletionPump {
    static_assert(N>0 && N<=65536, "bounded capacity");
    static_assert(GenerationLimit>0, "nonzero generation limit");
    struct Identity {};
    static std::shared_ptr<const Identity>& local_identity() {
        static thread_local std::shared_ptr<const Identity> id;
        return id;
    }
    static auto bind_owner() {
        auto& id=local_identity();
        if(!id)id=std::make_shared<const Identity>();
        return id;
    }
public:
    class Ticket {
        friend class OwnerCompletionPump;
        std::shared_ptr<const Identity> pump_;
        std::size_t slot_;
        std::uint64_t generation_;
        Ticket(std::shared_ptr<const Identity> p,std::size_t s,std::uint64_t g)
          :pump_(std::move(p)),slot_(s),generation_(g){}
    public:
        Ticket(const Ticket&)=default;
        Ticket& operator=(const Ticket&)=default;
    };
    enum class Result { ran, timeout, drained, foreign, busy };
private:
    enum class Phase { free, reserved, ready, running };
    struct Slot { Phase phase=Phase::free; std::uint64_t generation=0,value=0; };
    const std::shared_ptr<const Identity> owner_=bind_owner();
    const std::shared_ptr<const Identity> identity_=std::make_shared<const Identity>();
    std::mutex mutex_;
    std::condition_variable cv_;
    std::array<Slot,N> slots_{};
    std::array<std::size_t,N> ready_{};
    std::array<std::size_t,N> free_{};
    std::size_t free_count_=N,free_head_=0,free_tail_=0;
    std::size_t head_=0,tail_=0,count_=0,live_=0;
    bool sealed_=false,active_=false;
    static std::size_t advance(std::size_t i){return i+1==N?0:i+1;}
    bool valid(const Ticket& t) const {
        return t.pump_.get()==identity_.get() && t.slot_<N && slots_[t.slot_].generation==t.generation_;
    }
    void release(std::size_t i){
        auto& s=slots_[i];s.phase=Phase::free;s.value=0;--live_;
        if(s.generation<GenerationLimit){free_[free_tail_]=i;free_tail_=advance(free_tail_);++free_count_;}
    }
    struct Exit {
        OwnerCompletionPump& pump; std::size_t slot;
        ~Exit(){
            {std::lock_guard<std::mutex> hold(pump.mutex_);pump.release(slot);pump.active_=false;}
            pump.cv_.notify_one();
        }
    };
public:
    OwnerCompletionPump():OwnerCompletionPump(0){}
    // Seeded host-only constructor. Keep FIFO reuse even near exhaustion.
    explicit OwnerCompletionPump(std::uint64_t initial_generation){
        if(initial_generation>GenerationLimit)throw std::invalid_argument("generation seed exceeds limit");
        if(initial_generation==GenerationLimit)free_count_=0;
        for(std::size_t i=0;i<N;++i){
            slots_[i].generation=initial_generation;
            free_[i]=i;
        }
    }
    // Reserve before initiating I/O. Exhausted generations permanently retire
    // their slot; no wrapping, no caller-supplied identity or generation.
    std::optional<Ticket> reserve(){
        std::lock_guard<std::mutex> hold(mutex_);
        if(sealed_||free_count_==0)return {};
        const auto i=free_[free_head_];free_head_=advance(free_head_);--free_count_;auto& s=slots_[i];
        ++s.generation;s.phase=Phase::reserved;++live_;
        return Ticket(identity_,i,s.generation);
    }
    // Complete an accepted reservation, including after seal. Publish and
    // predicate update are one locked transition. Duplicate/stale tickets fail.
    bool complete(const Ticket& t,std::uint64_t value){
        {std::lock_guard<std::mutex> hold(mutex_);
         if(!valid(t)||slots_[t.slot_].phase!=Phase::reserved)return false;
         auto& s=slots_[t.slot_];s.value=value;s.phase=Phase::ready;
         ready_[tail_]=t.slot_;tail_=advance(tail_);++count_;}
        cv_.notify_one();return true;
    }
    // Cancellation only wins before completion. A ready or active callback
    // must drain; cancellation of external I/O is a separate host obligation.
    bool cancel(const Ticket& t){
        {std::lock_guard<std::mutex> hold(mutex_);
         if(!valid(t)||slots_[t.slot_].phase!=Phase::reserved)return false;
         release(t.slot_);}
        cv_.notify_one();return true;
    }
    void seal(){
        {std::lock_guard<std::mutex> hold(mutex_);sealed_=true;}
        cv_.notify_one();
    }
    // Stable terminal predicate: once sealed and empty, no future reserve
    // or completion can create new live work. Does not imply physical I/O
    // termination outside this ledger.
    bool sealed_and_drained(){
        std::lock_guard<std::mutex> hold(mutex_);
        return sealed_ && live_==0 && !active_;
    }
    // Coherent diagnostic snapshot, not physical I/O retirement or admission authority.
    struct ResourceSnapshot {
        std::size_t capacity,free,reserved,ready,running,retired;
        bool sealed,drained;
    };
    [[nodiscard]] ResourceSnapshot resource_snapshot(){
        std::lock_guard<std::mutex> hold(mutex_);
        const std::size_t running=active_?1:0;
        return {N,free_count_,live_-count_-running,count_,running,
                N-free_count_-live_,sealed_,sealed_&&live_==0&&!active_};
    }
    // Owner-only advisory guard for a composed dispatch path. Only the owner
    // can start a callback, so the result remains valid on its current stack
    // until it enters another pump operation. Not an external execution lease.
    bool can_dispatch_here(){
        if(local_identity().get()!=owner_.get())return false;
        std::lock_guard<std::mutex> hold(mutex_);
        return !active_;
    }
    template<class F> Result run_one(std::chrono::milliseconds timeout,F&& f){
        if(local_identity().get()!=owner_.get())return Result::foreign;
        std::unique_lock<std::mutex> hold(mutex_);
        if(active_)return Result::busy;
        // Already-ready/drained outcomes never enter the timed helper.
        // Keep the predicate and claim under the same mutex.
        if(count_==0 && !(sealed_&&live_==0)){
            if(timeout<=std::chrono::milliseconds::zero())return Result::timeout;
            if(!cv_.wait_for(hold,timeout,[&]{return count_!=0||(sealed_&&live_==0);}))return Result::timeout;
        }
        if(count_==0)return Result::drained;
        const auto i=ready_[head_];head_=advance(head_);--count_;
        const auto value=slots_[i].value;slots_[i].phase=Phase::running;active_=true;
        hold.unlock();Exit exit{*this,i};std::forward<F>(f)(value);return Result::ran;
    }
};
} // namespace oreslang::runtime
