#pragma once
// Trusted host accounting substrate. The ledger must outlive every receipt.
// Tracks policy charge and requested backing reservation, not allocator metadata or RSS.
// No automatic refund: the owner acknowledges actual reclamation.
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <utility>

namespace atto_reservation_v1 {
template<std::size_t N>
class Ledger final {
#ifdef ATTO_LEDGER_FINAL_GENERATION_TEST
    friend struct BoundaryTestAccess;
#endif
    struct Entry { std::uint64_t generation=1, charge=0, reserved=0; };
    std::array<Entry,N> entries_{};
    const std::uint64_t cap_, physical_cap_;
    std::uint64_t used_=0, physical_used_=0;
    mutable std::mutex gate_;
public:
    class Receipt final {
        friend class Ledger;
        const Ledger* owner_;
        std::size_t slot_;
        std::uint64_t generation_, bytes_, reserved_;
        Receipt(const Ledger* owner,std::size_t slot,std::uint64_t generation,std::uint64_t bytes,std::uint64_t reserved) noexcept
          :owner_(owner),slot_(slot),generation_(generation),bytes_(bytes),reserved_(reserved){}
    public:
        Receipt(const Receipt&)=delete;
        Receipt& operator=(const Receipt&)=delete;
        Receipt& operator=(Receipt&&)=delete;
        Receipt(Receipt&& other) noexcept
          :owner_(std::exchange(other.owner_,nullptr)),slot_(other.slot_),generation_(other.generation_),bytes_(other.bytes_),reserved_(other.reserved_){}
        ~Receipt()=default;
    };
    explicit Ledger(std::uint64_t cap) noexcept:Ledger(cap,cap){}
    Ledger(std::uint64_t cap,std::uint64_t physical_cap) noexcept:cap_(cap),physical_cap_(physical_cap){}
    Ledger(const Ledger&)=delete;
    Ledger& operator=(const Ledger&)=delete;
    std::uint64_t used() const {std::lock_guard lock(gate_);return used_;}
    struct Usage { std::uint64_t charged, reserved; };
    Usage usage() const {std::lock_guard lock(gate_);return {used_,physical_used_};}
    [[nodiscard]] std::optional<Receipt> reserve(std::uint64_t bytes){return reserve(bytes,bytes);}
    [[nodiscard]] std::optional<Receipt> reserve(std::uint64_t bytes,std::uint64_t reserved){
        std::lock_guard lock(gate_);
        if(bytes==0||reserved<bytes||bytes>cap_-used_||reserved>physical_cap_-physical_used_)return std::nullopt;
        for(std::size_t i=0;i<N;++i){
            auto& e=entries_[i];
            if(e.charge!=0||e.generation==std::numeric_limits<std::uint64_t>::max())continue;
            Receipt r(this,i,e.generation,bytes,reserved);
            e.charge=bytes;
            e.reserved=reserved;
            physical_used_+=reserved;
            used_+=bytes;
            return std::optional<Receipt>(std::move(r));
        }
        return std::nullopt;
    }
    // Requires a trusted owner to have released the backing (or not allocated it).
    // A rejected acknowledgement preserves both receipt and ledger state.
    // Concurrent acknowledgements may share a stable receipt; moving or destroying
    // it requires external synchronization. A successful acknowledgement retires
    // its generation, leaving receipt identity unchanged until an explicit move.
    [[nodiscard]] bool acknowledge_reclaim(Receipt& r){
        std::lock_guard lock(gate_);
        if(r.owner_!=this||r.slot_>=N)return false;
        auto& e=entries_[r.slot_];
        if(e.charge==0||e.generation!=r.generation_||e.charge!=r.bytes_||e.reserved!=r.reserved_)return false;
        used_-=e.charge;
        physical_used_-=e.reserved;
        e.reserved=0;
        e.charge=0;
        ++e.generation;
        return true;
    }
};
}
