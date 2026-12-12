#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>
#include <utility>

// Trusted host obligation ledger only. Scheduler dispatch and physical I/O
// fencing must be enforced by the caller. No guest authority is implied.
namespace atto::host {
class ActorRetirementLedgerV1 final {
    struct Identity {};
    enum class Stage { Free, Handler, Io, IoCancelRequested, Callback };
    struct Slot { std::uint64_t serial=0; Stage stage=Stage::Free; };
public:
    class Ticket {
        friend class ActorRetirementLedgerV1;
        std::shared_ptr<const Identity> owner_;
        std::size_t index_;
        std::uint64_t serial_;
        Ticket(std::shared_ptr<const Identity> owner, std::size_t index, std::uint64_t serial) noexcept
            : owner_(std::move(owner)), index_(index), serial_(serial) {}
    public:
        Ticket(const Ticket&)=default;
        Ticket(Ticket&&) noexcept=default;
        Ticket& operator=(const Ticket&)=default;
        Ticket& operator=(Ticket&&) noexcept=default;
    };
    struct Stats {
        std::size_t handlers, io, callbacks;
        bool closing, retired;
    };
    explicit ActorRetirementLedgerV1(std::size_t limit)
        : slots_(checked(limit)), free_(limit), available_(limit), owner_(std::make_shared<Identity>()) {
        for(std::size_t i=0;i<limit;++i) free_[i]=limit-1-i;
    }
    Ticket begin_handler() {
        std::lock_guard<std::mutex> lock(mutex_);
        if(closing_) throw std::logic_error("closing");
        return add(Stage::Handler);
    }
    Ticket launch_io(const Ticket& handler) {
        std::lock_guard<std::mutex> lock(mutex_);
        require(handler,Stage::Handler);
        return add(Stage::Io);
    }
    // Intent only: retain the obligation until physical completion.
    bool request_cancel(const Ticket& t) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& slot=require_io(t);
        if(slot.stage==Stage::IoCancelRequested) return false;
        slot.stage=Stage::IoCancelRequested; return true;
    }
    void complete_io(const Ticket& t) {
        std::lock_guard<std::mutex> lock(mutex_);
        require_io(t).stage=Stage::Callback;
    }
    void start_callback(const Ticket& t) {
        std::lock_guard<std::mutex> lock(mutex_);
        require(t,Stage::Callback).stage=Stage::Handler;
    }
    void finish_handler(const Ticket& t) {
        std::lock_guard<std::mutex> lock(mutex_);
        require(t,Stage::Handler).stage=Stage::Free;
        free_[available_++]=t.index_;
    }
    void close() { std::lock_guard<std::mutex> lock(mutex_); closing_=true; }
    bool try_retire() {
        std::lock_guard<std::mutex> lock(mutex_);
        if(!closing_||available_!=slots_.size()) return false;
        retired_=true; return true;
    }
    Stats stats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        Stats s{0,0,0,closing_,retired_};
        for(const auto& slot:slots_) {
            if(slot.stage==Stage::Handler)++s.handlers;
            else if(slot.stage==Stage::Io||slot.stage==Stage::IoCancelRequested)++s.io;
            else if(slot.stage==Stage::Callback)++s.callbacks;
        }
        return s;
    }
private:
    static std::size_t checked(std::size_t n) {
        if(n<1||n>4096) throw std::invalid_argument("bounds");
        return n;
    }
    Ticket add(Stage stage) {
        if(retired_) throw std::logic_error("retired");
        if(!available_) throw std::logic_error("full");
        if(serial_==std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("exhausted");
        const auto index=free_[--available_];
        slots_[index]={++serial_,stage};
        return Ticket(owner_,index,serial_);
    }
    Slot& lookup(const Ticket& t) {
        if(t.owner_!=owner_||t.index_>=slots_.size()) throw std::logic_error("obligation");
        auto& slot=slots_[t.index_];
        if(slot.serial!=t.serial_) throw std::logic_error("obligation");
        return slot;
    }
    Slot& require(const Ticket& t,Stage stage) {
        auto& slot=lookup(t);
        if(slot.stage!=stage) throw std::logic_error("obligation");
        return slot;
    }
    Slot& require_io(const Ticket& t) {
        auto& slot=lookup(t);
        if(slot.stage!=Stage::Io&&slot.stage!=Stage::IoCancelRequested) throw std::logic_error("obligation");
        return slot;
    }
    mutable std::mutex mutex_;
    std::vector<Slot> slots_;
    std::vector<std::size_t> free_;
    std::size_t available_;
    const std::shared_ptr<const Identity> owner_;
    std::uint64_t serial_=0;
    bool closing_=false,retired_=false;
};
} // namespace atto::host
