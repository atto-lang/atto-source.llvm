#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
namespace atto_cbc_v1 {
// Fixed topology, arbitrary depth bounded by Nodes. Parent indices must precede
// children. Charges include local and descendant debt. No dynamic metadata.
// Caller must synchronize backing ownership and relinquish it before retirement.
template<std::size_t Pools,std::size_t Nodes,std::size_t Slots,
         std::uint64_t GenerationLimit=std::numeric_limits<std::uint64_t>::max()>
class TreeLedger final {
    static_assert(Pools && Nodes && Slots && GenerationLimit>=2);
public:
    using Counts=std::array<std::uint64_t,Pools>;
    using Snapshot=std::array<Counts,Nodes>;
    using Parents=std::array<std::size_t,Nodes>;
    using Clock=std::chrono::steady_clock;
    enum class Drain { invalid_node, open, pending, drained };
    struct Status { bool closed; std::size_t active; };
    class Handle {
        friend class TreeLedger;
        std::uint64_t id_,gen_; std::size_t slot_;
        Handle(std::uint64_t id,std::uint64_t gen,std::size_t slot):id_(id),gen_(gen),slot_(slot){}
    };
private:
    static constexpr auto identity_limit=std::numeric_limits<std::uint64_t>::max();
    inline static std::atomic<std::uint64_t> next_id_{1};
    static std::uint64_t identity() noexcept {
        auto n=next_id_.load(std::memory_order_relaxed);
        while(n!=identity_limit) if(next_id_.compare_exchange_weak(n,n+1,std::memory_order_relaxed)) return n;
        return 0;
    }
    using Path=std::array<bool,Nodes>;
    struct Entry { Counts charge{};std::size_t node=0;std::uint64_t gen=1;bool active=false; };
    const Parents parent_;const Snapshot cap_;const std::uint64_t id_=identity();
    Snapshot used_{};std::array<Entry,Slots> slots_{};std::mutex gate_;
    Path closed_{};std::condition_variable changed_;
    Path path(std::size_t n) const noexcept {
        Path p{};for(;;){p[n]=true;if(n==0)return p;n=parent_[n];}
    }
    bool closed_path(const Path& p) const noexcept {
        for(std::size_t n=0;n<Nodes;++n)if(p[n]&&closed_[n])return true;
        return false;
    }
    std::size_t active_in(std::size_t node) const noexcept {
        std::size_t count=0;
        for(const auto& e:slots_)if(e.active&&path(e.node)[node])++count;
        return count;
    }
    Entry* lookup(const Handle& h) noexcept {
        if(!id_||h.id_!=id_||h.slot_>=Slots)return nullptr;
        auto& e=slots_[h.slot_];return e.active&&e.gen==h.gen_?&e:nullptr;
    }
    bool fits(const Path& old,const Path& dest,const Counts& q) const noexcept {
        for(std::size_t n=0;n<Nodes;++n)if(dest[n]&&!old[n])
            for(std::size_t p=0;p<Pools;++p)if(q[p]>cap_[n][p]-used_[n][p])return false;
        return true;
    }
    void apply(const Path& old,const Path& dest,const Counts& q) noexcept {
        for(std::size_t n=0;n<Nodes;++n)for(std::size_t p=0;p<Pools;++p){
            if(old[n]&&!dest[n])used_[n][p]-=q[p];
            if(dest[n]&&!old[n])used_[n][p]+=q[p];
        }
    }
public:
    TreeLedger(Parents parents,Snapshot caps):parent_(parents),cap_(caps){
        if(parent_[0]!=0)throw std::invalid_argument("root parent");
        for(std::size_t n=1;n<Nodes;++n)if(parent_[n]>=n)throw std::invalid_argument("parent order");
    }
    TreeLedger(const TreeLedger&)=delete;TreeLedger& operator=(const TreeLedger&)=delete;
    ~TreeLedger() noexcept {for(const auto& e:slots_)if(e.active)std::terminate();}
    Snapshot used(){std::lock_guard lock(gate_);return used_;}
    // Closure is irreversible and inherited. No new ownership can enter or
    // move within a closed subtree. A transfer out to an open path is allowed;
    // this drains the source subtree but does not reclaim physical backing.
    bool close_subtree(std::size_t node){
        std::lock_guard lock(gate_);
        if(node>=Nodes||closed_path(path(node)))return false;
        closed_[node]=true;return true;
    }
    std::optional<Status> status(std::size_t node){
        std::lock_guard lock(gate_);if(node>=Nodes)return std::nullopt;
        return Status{closed_path(path(node)),active_in(node)};
    }
    // Count live receipts, including zero-charge reservations. This is an
    // observation only: no cancellation, reclamation or forced refund.
    // All waiters and handles must be synchronized with ledger destruction.
    Drain wait_until_drained(std::size_t node,Clock::time_point deadline){
        std::unique_lock lock(gate_);if(node>=Nodes)return Drain::invalid_node;
        if(!closed_path(path(node)))return Drain::open;
        return changed_.wait_until(lock,deadline,[&]{return active_in(node)==0;})
            ? Drain::drained : Drain::pending;
    }
    std::optional<Handle> reserve(std::size_t node,const Counts& q){
        std::lock_guard lock(gate_);if(!id_||node>=Nodes)return std::nullopt;
        const auto dest=path(node);if(closed_path(dest)||!fits({},dest,q))return std::nullopt;
        for(std::size_t i=0;i<Slots;++i){auto& e=slots_[i];if(e.active||e.gen==GenerationLimit)continue;
            apply({},dest,q);e.active=true;e.node=node;e.charge=q;return Handle(id_,e.gen,i);}
        return std::nullopt;
    }
    std::optional<Handle> transfer(const Handle& h,std::size_t node){
        std::lock_guard lock(gate_);auto e=lookup(h);
        if(!e||node>=Nodes||node==e->node||e->gen>=GenerationLimit-1)return std::nullopt;
        const auto old=path(e->node),dest=path(node);if(closed_path(dest)||!fits(old,dest,e->charge))return std::nullopt;
        apply(old,dest,e->charge);e->node=node;++e->gen;changed_.notify_all();return Handle(id_,e->gen,h.slot_);
    }
    bool retire(const Handle& h){
        std::lock_guard lock(gate_);auto e=lookup(h);if(!e)return false;
        apply(path(e->node),{},e->charge);e->active=false;e->charge={};++e->gen;changed_.notify_all();return true;
    }
};
}
