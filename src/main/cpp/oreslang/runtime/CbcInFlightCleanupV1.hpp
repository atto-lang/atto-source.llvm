#pragma once
#include "CbcDropOrderV1.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>
#include <type_traits>
namespace atto_cbc_v1 {
// Process-local, fixed-slot owning reference. One callback per tick. Independent
// slots may execute concurrently. External synchronization of registry lifetime
// and incoming owners required. Destructors must return, never destroy registry,
// and dependencies must be contained within a slot. No forced interruption.
template<class T,std::size_t N,std::size_t Slots> class InFlightCleanup final {
    static_assert(Slots>0 && std::is_nothrow_destructible_v<T>);
public:
    using Graph=DropGraph<N>;
    using Owners=std::array<std::unique_ptr<T>,N>;
    enum class Tick { idle,busy,paused,completed,cancelled };
    // Point-in-time snapshot under the gate. Pending includes in-flight callbacks.
    struct Status { bool closed; std::size_t occupied,inflight,pending; };
    using Clock=std::chrono::steady_clock;
    enum class DrainWait { not_closed, drained, deadline_expired };
    class Handle final {
        friend class InFlightCleanup;
        std::uint64_t id_,generation_;std::size_t slot_;
        Handle(std::uint64_t id,std::uint64_t g,std::size_t s):id_(id),generation_(g),slot_(s){}
    public:
        std::size_t slot() const noexcept{return slot_;}
    };
private:
    static constexpr auto limit=std::numeric_limits<std::uint64_t>::max();
    inline static std::atomic<std::uint64_t> next_id_{1};
    static std::uint64_t allocate() noexcept {
        auto id=next_id_.load(std::memory_order_relaxed);
        while(id!=limit)if(next_id_.compare_exchange_weak(id,id+1,std::memory_order_relaxed))return id;
        return 0;
    }
    struct Slot {
        Owners owners{};typename Graph::Plan plan{};
        std::uint64_t generation=1;std::size_t cursor=0;
        bool occupied=false,inflight=false,cancel=false;
    };
    const std::uint64_t id_=allocate();
    std::mutex gate_;std::condition_variable changed_;std::array<Slot,Slots> slots_{};
    std::size_t next_=0;bool closing_=false,destroying_=false;
    bool valid(const Handle& h) const noexcept {
        return id_&&h.id_==id_&&h.slot_<Slots&&slots_[h.slot_].occupied&&slots_[h.slot_].generation==h.generation_;
    }
    bool drained_locked() const noexcept {
        for(const auto& s:slots_)if(s.occupied)return false;
        return true;
    }
    Tick retire(Slot& s) noexcept {
        auto result=s.cancel?Tick::cancelled:Tick::completed;
        s.occupied=false;s.cancel=false;++s.generation;changed_.notify_all();return result;
    }
    Tick step(bool draining) noexcept {
        std::unique_lock lock(gate_);
        if(destroying_&&!draining)return Tick::busy;
        bool pending=false;
        for(std::size_t scanned=0;scanned<Slots;++scanned){
            auto i=next_;next_=(next_+1)%Slots;auto& s=slots_[i];
            if(!s.occupied)continue;
            pending=true;if(s.inflight)continue;
            if(s.cursor==s.plan.count)return retire(s);
            auto u=s.plan.order[s.cursor];
            s.inflight=true;auto owner=std::move(s.owners[u]);
            lock.unlock();owner.reset();lock.lock();
            ++s.cursor;s.inflight=false;
            if(s.cursor==s.plan.count)return retire(s);
            return Tick::paused;
        }
        return pending?Tick::busy:Tick::idle;
    }
public:
    InFlightCleanup()=default;
    InFlightCleanup(const InFlightCleanup&)=delete;
    InFlightCleanup& operator=(const InFlightCleanup&)=delete;
    ~InFlightCleanup() noexcept {
        {std::lock_guard lock(gate_);closing_=true;destroying_=true;}
        for(;;){auto r=step(true);if(r==Tick::idle)break;if(r==Tick::busy)std::terminate();}
    }
    std::optional<Handle> admit(const Graph& g,Owners& owners) noexcept {
        std::lock_guard lock(gate_);if(closing_||!id_)return std::nullopt;
        typename Graph::Mask live=0;for(unsigned i=0;i<N;++i)if(owners[i])live|=typename Graph::Mask{1}<<i;
        auto p=g.plan(live);if(!p)return std::nullopt;
        for(std::size_t i=0;i<Slots;++i){auto& s=slots_[i];
            if(s.occupied||s.generation==limit)continue;
            s.plan=*p;s.cursor=0;s.cancel=false;s.inflight=false;s.occupied=true;
            s.owners=std::move(owners);return Handle(id_,s.generation,i);
        }
        return std::nullopt;
    }
    bool request_cancel(const Handle& h) noexcept {
        std::lock_guard lock(gate_);if(destroying_||!valid(h))return false;
        auto& s=slots_[h.slot_];if(s.cancel)return false;s.cancel=true;return true;
    }
    // Closing admission is irreversible. Existing handles remain cancellable
    // and ordinary ticks continue to drain; this never waits for a callback.
    bool close_admission() noexcept {
        std::lock_guard lock(gate_);
        if(closing_)return false;
        closing_=true;return true;
    }
    Status status() noexcept {
        std::lock_guard lock(gate_);Status out{closing_,0,0,0};
        for(const auto& s:slots_)if(s.occupied){
            ++out.occupied;out.inflight+=s.inflight;out.pending+=s.plan.count-s.cursor;
        }
        return out;
    }
    // Observation only: no callbacks run on the waiting thread. A timeout
    // neither cancels nor removes owners. The scheduler must keep advancing.
    // Never wait from a callback on this registry. External lifetime synchronization
    // includes waiters. Deadline is not a hard real-time mutex-acquisition bound.
    DrainWait wait_until_drained(Clock::time_point deadline) noexcept {
        std::unique_lock lock(gate_);
        if(!closing_)return DrainWait::not_closed;
        return changed_.wait_until(lock,deadline,[this]{return drained_locked();})
            ?DrainWait::drained:DrainWait::deadline_expired;
    }
    Tick tick() noexcept{return step(false);}
};
}
