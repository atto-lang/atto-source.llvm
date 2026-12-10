// Standalone fixed-capacity scheduler reference. Not a guest runtime.
#include <array>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <limits>
#include <mutex>
#include <condition_variable>
#include <optional>
#include <thread>
#include <barrier>
#include <atomic>

struct Identity {
    uint64_t descriptor, actor, generation, wait_epoch;
    bool operator==(const Identity&) const = default;
};
struct Ticket {
    uint64_t table;
    size_t slot;
    uint64_t serial;
    Identity identity;
    bool operator==(const Ticket&) const = default;
};
enum class Outcome { pending, admitted, cancelled, failed };
struct Receipt { Ticket ticket; Outcome outcome; uint64_t frame; };

template<size_t N, uint64_t Limit=std::numeric_limits<uint64_t>::max()>
class ReadyTable {
    static_assert(N > 0 && Limit > 0);
    struct Slot {
        uint64_t serial=0, frame=0;
        Identity identity{};
        Outcome outcome=Outcome::pending;
        bool live=false, armed=false, retired=false, queued=false;
    };
    const uint64_t table_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::array<Slot,N> slots_{};
    std::array<size_t,N> queue_{};
    size_t head_=0, count_=0;
    bool sealed_=false;
    Slot* match(Ticket t) {
        if(t.table!=table_ || t.slot>=N) return nullptr;
        auto& s=slots_[t.slot];
        return s.live && s.serial==t.serial && s.identity==t.identity ? &s : nullptr;
    }
    void publish(size_t i, Slot& s) {
        if(!s.retired || s.outcome==Outcome::pending || s.queued) return;
        assert(count_<N); // each live slot owns one reserved queue credit
        queue_[(head_+count_)%N]=i;
        ++count_; s.queued=true;
        ready_.notify_one();
    }
    bool stopped() const {
        if(!sealed_) return false;
        for(const auto& s:slots_) if(s.live) return false;
        return true;
    }
    std::optional<Receipt> pop_locked() {
        if(!count_) return {};
        auto i=queue_[head_]; head_=(head_+1)%N; --count_;
        auto& s=slots_[i]; assert(s.live && s.queued && s.retired && s.outcome!=Outcome::pending);
        Receipt r{Ticket{table_,i,s.serial,s.identity},s.outcome,s.frame};
        auto serial=s.serial; s=Slot{}; s.serial=serial;
        if(stopped()) ready_.notify_all();
        return r;
    }
public:
    // Trusted runtime supplies a nonzero, never-reused table ID.
    explicit ReadyTable(uint64_t table):table_(table) {}
    std::optional<Ticket> reserve(Identity identity) {
        std::lock_guard lock(mutex_);
        if(!table_ || sealed_ || !identity.descriptor || !identity.actor || !identity.generation || !identity.wait_epoch) return {};
        for(const auto& s:slots_) if(s.live && s.identity==identity) return {};
        for(size_t i=0;i<N;++i) {
            auto& s=slots_[i];
            if(s.live || s.serial==Limit) continue;
            auto serial=s.serial+1;
            s=Slot{}; s.serial=serial; s.identity=identity; s.live=true;
            return Ticket{table_,i,serial,identity};
        }
        return {};
    }
    // Arm before exposing a ticket to a provider. Seal fences new arms.
    bool arm(Ticket t) {
        std::lock_guard lock(mutex_);
        auto* s=match(t);
        if(!s || s->armed || sealed_) return false;
        s->armed=true; return true;
    }
    // Only the unarmed owner may roll back. Never reset the serial.
    bool rollback(Ticket t) {
        std::lock_guard lock(mutex_);
        auto* s=match(t);
        if(!s || s->armed) return false;
        auto serial=s->serial; *s=Slot{}; s->serial=serial;
        if(stopped()) ready_.notify_all();
        return true;
    }
    // Only the channel's authoritative admission owner may settle.
    bool complete(Ticket t, Outcome o) {
        std::lock_guard lock(mutex_);
        auto* s=match(t);
        if(!s || !s->armed || s->outcome!=Outcome::pending ||
           (o!=Outcome::admitted && o!=Outcome::cancelled && o!=Outcome::failed)) return false;
        s->outcome=o; publish(t.slot,*s); return true;
    }
    // Caller must stop all physical frame access before calling retire.
    bool retire(Ticket t, uint64_t frame) {
        std::lock_guard lock(mutex_);
        auto* s=match(t);
        if(!s || !s->armed || s->retired) return false;
        s->frame=frame; s->retired=true; publish(t.slot,*s); return true;
    }
    std::optional<Receipt> dispatch() {
        std::lock_guard lock(mutex_);
        return pop_locked();
    }
    // Idle worker waits atomically on the predicate, including spurious wakes.
    // Null means sealed and drained, never merely temporarily empty.
    std::optional<Receipt> wait_dispatch() {
        std::unique_lock lock(mutex_);
        ready_.wait(lock,[this]{return count_!=0 || stopped();});
        return pop_locked();
    }
    // Admission owner must arbitrate shutdown against actual channel commit
    // before reporting failure. Seal only prevents new reservations here.
    void seal() { std::lock_guard lock(mutex_); sealed_=true; ready_.notify_all(); }
    std::pair<size_t,size_t> accounting() {
        std::lock_guard lock(mutex_);
        size_t live=0,queued=0;
        for(const auto& s:slots_) { live+=s.live; queued+=s.queued; }
        assert(queued==count_ && count_<=live && live<=N);
        return {live,count_};
    }
};
