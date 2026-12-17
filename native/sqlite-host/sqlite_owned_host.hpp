#ifndef ATTO_SQLITE_OWNED_HOST_HPP
#define ATTO_SQLITE_OWNED_HOST_HPP
extern "C" {
#include "sqlite_owned_gate.h"
}
#include <exception>
#include <utility>
namespace atto::sqlite {
// Trusted native host binding only. No guest FFI or scheduler integration.
class Event final {
    atto_sqlite_outbox_event event_{};
    friend class Host;
public:
    Event() = default;
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
    Event(Event&& other) noexcept : event_(std::exchange(other.event_, {})) {}
    Event& operator=(Event&& other) noexcept {
        if (this != &other) { atto_sqlite_free_outbox_event(&event_); event_ = std::exchange(other.event_, {}); }
        return *this;
    }
    ~Event() { atto_sqlite_free_outbox_event(&event_); }
    const atto_sqlite_outbox_event& identity() const noexcept { return event_; }
};
class Host final {
    atto_sqlite_gate* gate_ = nullptr;
    const atto_sqlite_owner owner_;
public:
    explicit Host(atto_sqlite_owner owner) : owner_(owner) {}
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;
    Host(Host&&) = delete;
    Host& operator=(Host&&) = delete;
    // Outstanding transport must drain before destruction. Violation fails closed,
    // never frees a live handle or silently leaks the native owner.
    ~Host() noexcept { if (gate_ && close() != GATE_OK) std::terminate(); }
    atto_gate_status open(uint64_t id, const char* path) {
        if (gate_) return GATE_BUSY;
        return atto_gate_open(owner_, id, path, &gate_);
    }
    atto_gate_status put(const char* id,const uint8_t digest[32],const char* key,int64_t revision,
                         const void* data,size_t length,int64_t count,int64_t bytes,atto_sqlite_result& result) {
        return atto_gate_put(gate_,owner_,id,digest,key,revision,data,length,count,bytes,&result);
    }
    atto_gate_status begin(size_t max, atto_sqlite_ticket& ticket, Event& event) {
        Event result; atto_sqlite_ticket candidate{};
        auto rc=atto_gate_begin(gate_,owner_,max,&candidate,&result.event_);
        if (rc==GATE_OK) { ticket=candidate; event=std::move(result); }
        return rc;
    }
    atto_gate_status cancel(atto_sqlite_ticket ticket) { return atto_gate_cancel(gate_,owner_,ticket); }
    // Caller authenticates the receipt, ensures network retirement and normalizes its identity.
    atto_gate_status finish(atto_sqlite_ticket ticket,const Event* receipt,int64_t seq,atto_sqlite_status& ack) {
        return atto_gate_finish(gate_,owner_,ticket,receipt?&receipt->event_:nullptr,seq,&ack);
    }
    atto_gate_status close() {
        if (!gate_) return GATE_OK;
        auto rc=atto_gate_retire(gate_,owner_);
        if (rc!=GATE_OK&&rc!=GATE_RETIRED) return rc;
        return atto_gate_destroy(&gate_,owner_);
    }
};
}
#endif
