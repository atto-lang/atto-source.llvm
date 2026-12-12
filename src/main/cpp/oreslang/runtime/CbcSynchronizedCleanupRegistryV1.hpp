#pragma once
#include "CbcOwnedDropV1.hpp"
#include <limits>
#include <atomic>
#include <mutex>
namespace atto_cbc_v1 {
// Fixed-capacity synchronized host reference. All operations linearize under
// one recursive mutex; a callback may observe busy/rejected on reentry.
// Callbacks must not wait for other threads to enter this registry. Destruction
// requires external lifetime synchronization (no concurrent callers). Numeric
// registry identities are process-local, per specialization, and never reused.
// Not an interruptible, lock-free or distributed cancellation protocol.
template<class T, std::size_t N, std::size_t Slots, class Generation=std::uint64_t>
class SynchronizedCleanupRegistry final {
    static_assert(Slots>0 && std::is_integral_v<Generation> && std::is_unsigned_v<Generation> && !std::is_same_v<Generation,bool>);
    using Owner=OwnedDrop<T,N>;
    struct Slot { Generation generation=1; std::optional<Owner> owner; };
    inline static std::atomic<std::uint64_t> next_identity_{1};
    static std::uint64_t allocate_identity() noexcept {
        auto id=next_identity_.load(std::memory_order_relaxed);
        while(id!=std::numeric_limits<std::uint64_t>::max()) {
            if(next_identity_.compare_exchange_weak(id,id+1,std::memory_order_relaxed))return id;
        }
        return 0; // fail closed on identity exhaustion
    }
    const std::uint64_t identity_=allocate_identity();
    mutable std::recursive_mutex gate_;
    std::array<Slot,Slots> slots_{};
    std::size_t next_=0;
    bool busy_=false;
public:
    using Graph=typename Owner::Graph;
    using Owners=typename Owner::Owners;
    enum class Tick { idle, busy, paused, completed, cancelled };
    class Handle final {
        friend class SynchronizedCleanupRegistry;
        std::uint64_t registry_;
        std::size_t index_;
        Generation generation_;
        Handle(std::uint64_t r,std::size_t i,Generation g) noexcept:registry_(r),index_(i),generation_(g){}
    public:
        [[nodiscard]] std::size_t slot() const noexcept{return index_;}
        [[nodiscard]] Generation generation() const noexcept{return generation_;}
    };
    SynchronizedCleanupRegistry()=default;
    SynchronizedCleanupRegistry(const SynchronizedCleanupRegistry&)=delete;
    SynchronizedCleanupRegistry& operator=(const SynchronizedCleanupRegistry&)=delete;
    SynchronizedCleanupRegistry(SynchronizedCleanupRegistry&&)=delete;
    SynchronizedCleanupRegistry& operator=(SynchronizedCleanupRegistry&&)=delete;
    ~SynchronizedCleanupRegistry() noexcept {
        std::lock_guard lock(gate_);
        busy_=true;
        for(auto& s:slots_)s.owner.reset();
    }
    [[nodiscard]] bool contains(const Handle& h) const noexcept {
        std::lock_guard lock(gate_);
        if(busy_||!identity_||h.registry_!=identity_||h.index_>=Slots)return false;
        const auto& s=slots_[h.index_];return s.owner.has_value()&&s.generation==h.generation_;
    }
    [[nodiscard]] std::optional<Handle> admit(const Graph& graph,Owners& incoming) noexcept {
        std::lock_guard lock(gate_);
        if(busy_||!identity_)return std::nullopt;
        for(std::size_t i=0;i<Slots;++i){auto& s=slots_[i];
            if(s.owner||s.generation==std::numeric_limits<Generation>::max())continue;
            s.owner.emplace(graph,incoming);
            if(!s.owner->valid()){s.owner.reset();return std::nullopt;}
            return Handle(identity_,i,s.generation);
        }
        return std::nullopt;
    }
    [[nodiscard]] bool request_cancel(const Handle& h) noexcept {
        std::lock_guard lock(gate_);
        return contains(h)&&slots_[h.index_].owner->request_cancel();
    }
    // Advance one occupied slot per tick; rotate even on zero budget.
    [[nodiscard]] Tick tick(std::size_t budget) noexcept {
        std::lock_guard lock(gate_);
        if(busy_)return Tick::busy;
        for(std::size_t scanned=0;scanned<Slots;++scanned){
            auto i=next_;next_=(next_+1)%Slots;auto& s=slots_[i];
            if(!s.owner)continue;
            busy_=true;
            auto result=s.owner->advance(budget);
            if(result==Owner::Result::paused){busy_=false;return Tick::paused;}
            if(result!=Owner::Result::completed&&result!=Owner::Result::cancelled)std::terminate();
            s.owner.reset();++s.generation;
            busy_=false;
            return result==Owner::Result::cancelled?Tick::cancelled:Tick::completed;
        }
        return Tick::idle;
    }
};
}
