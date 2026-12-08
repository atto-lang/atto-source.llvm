#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>

namespace atto::runtime {
// Host reference. Single gate serializes allocation, access and release.
// Trusted allocator must return a fresh exact-size zeroed array without reentry.
// Logical payload only; allocator overhead and physical actor admission are external.
inline std::atomic<std::uint64_t> frame_budget_identity{1};
inline std::uint64_t fresh_frame_budget_identity() noexcept {
    auto n = frame_budget_identity.load(std::memory_order_relaxed);
    while (n != 0 && n != std::numeric_limits<std::uint64_t>::max())
        if (frame_budget_identity.compare_exchange_weak(n, n + 1, std::memory_order_relaxed)) return n;
    return 0;
}
template<std::size_t Actors, std::size_t Slots>
class ActorFrameBudgetV1 final {
    static_assert(Actors > 0 && Slots > 0);
public:
    using Buffer = std::unique_ptr<std::byte[]>;
    using Allocator = Buffer (*)(std::size_t) noexcept;
    class Token {
        friend class ActorFrameBudgetV1;
        std::uint64_t table_=0, serial_=0;
        std::size_t actor_=0, slot_=0;
        Token(std::uint64_t t,std::uint64_t s,std::size_t a,std::size_t i) noexcept
            :table_(t),serial_(s),actor_(a),slot_(i) {}
    public:
        Token() = default;
    };
    struct Snapshot { std::size_t total, actor; bool retired; };
private:
    struct Frame { Buffer bytes; std::size_t actor=0, size=0; std::uint64_t serial=0; };
    const std::uint64_t id_=fresh_frame_budget_identity();
    const std::size_t actor_limit_, total_limit_;
    const Allocator allocate_;
    std::mutex gate_;
    std::array<Frame,Slots> slots_{};
    std::array<std::size_t,Actors> used_{};
    std::uint64_t next_=1;
    std::size_t total_=0;
    bool retired_=false;
    static Buffer default_allocate(std::size_t n) noexcept { return Buffer(new(std::nothrow) std::byte[n]{}); }
    Frame* find(Token t,std::size_t actor) noexcept {
        if (retired_ || !id_ || t.table_!=id_ || t.actor_!=actor || actor>=Actors || t.slot_>=Slots) return nullptr;
        auto& f=slots_[t.slot_];
        return f.bytes && f.actor==actor && f.serial==t.serial_ ? &f : nullptr;
    }
    void release(Frame& f) noexcept {
        if(!f.bytes)return;
        volatile std::byte* p=f.bytes.get();
        for(std::size_t i=0;i<f.size;i++)p[i]=std::byte{0};
        f.bytes.reset();
        used_[f.actor]-=f.size; total_-=f.size;
        f.size=0; f.serial=0;
    }
public:
    ActorFrameBudgetV1(std::size_t actor_limit,std::size_t total_limit,Allocator alloc=default_allocate)
        :actor_limit_(actor_limit),total_limit_(total_limit),allocate_(alloc) {}
    ActorFrameBudgetV1(const ActorFrameBudgetV1&)=delete;
    ActorFrameBudgetV1& operator=(const ActorFrameBudgetV1&)=delete;
    // Object destruction requires external quiescence, as for any mutex owner.
    ~ActorFrameBudgetV1() noexcept { for(auto& f:slots_)release(f); }
    std::optional<Token> push(std::size_t actor,std::size_t n) {
        std::lock_guard<std::mutex> hold(gate_);
        if(retired_||!id_||!allocate_||actor>=Actors||!n||next_==std::numeric_limits<std::uint64_t>::max()
            ||n>actor_limit_-used_[actor]||n>total_limit_-total_)return std::nullopt;
        std::size_t i=0;while(i<Slots&&slots_[i].bytes)++i;
        if(i==Slots)return std::nullopt;
        used_[actor]+=n;total_+=n;
        auto b=allocate_(n);
        if(!b){used_[actor]-=n;total_-=n;return std::nullopt;}
        const auto serial=next_++;
        slots_[i]=Frame{std::move(b),actor,n,serial};
        return Token{id_,serial,actor,i};
    }
    bool write(Token t,std::size_t actor,std::size_t offset,std::byte value) {
        std::lock_guard<std::mutex> hold(gate_);auto* f=find(t,actor);
        if(!f||offset>=f->size)return false;
        f->bytes[offset]=value;return true;
    }
    std::optional<std::byte> read(Token t,std::size_t actor,std::size_t offset) {
        std::lock_guard<std::mutex> hold(gate_);auto* f=find(t,actor);
        if(!f||offset>=f->size)return std::nullopt;
        return f->bytes[offset];
    }
    bool pop(Token t,std::size_t actor) {
        std::lock_guard<std::mutex> hold(gate_);auto* f=find(t,actor);
        if(!f)return false;
        release(*f);return true;
    }
    Snapshot snapshot(std::size_t actor) {
        std::lock_guard<std::mutex> hold(gate_);
        return {total_,actor<Actors?used_[actor]:0,retired_};
    }
    // Caller supplies physical scheduler quiescence; no borrowed raw pointer escapes.
    void retire_quiesced() {
        std::lock_guard<std::mutex> hold(gate_);
        for(auto& f:slots_)release(f);
        retired_=true;
    }
};
} // namespace atto::runtime
