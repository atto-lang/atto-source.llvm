#pragma once
// Trusted host accounting substrate. The ledger must outlive every receipt.
// Charges requested backing bytes, not allocator metadata or RSS.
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
    struct Entry { std::uint64_t generation=1, charge=0; };
    std::array<Entry,N> entries_{};
    const std::uint64_t cap_;
    std::uint64_t used_=0;
    mutable std::mutex gate_;
public:
    class Receipt final {
        friend class Ledger;
        const Ledger* owner_;
        std::size_t slot_;
        std::uint64_t generation_, bytes_;
        Receipt(const Ledger* owner,std::size_t slot,std::uint64_t generation,std::uint64_t bytes) noexcept
          :owner_(owner),slot_(slot),generation_(generation),bytes_(bytes){}
    public:
        Receipt(const Receipt&)=delete;
        Receipt& operator=(const Receipt&)=delete;
        Receipt& operator=(Receipt&&)=delete;
        Receipt(Receipt&& other) noexcept
          :owner_(std::exchange(other.owner_,nullptr)),slot_(other.slot_),generation_(other.generation_),bytes_(other.bytes_){}
        ~Receipt()=default;
    };
    explicit Ledger(std::uint64_t cap) noexcept:cap_(cap){}
    Ledger(const Ledger&)=delete;
    Ledger& operator=(const Ledger&)=delete;
    std::uint64_t used() const {std::lock_guard lock(gate_);return used_;}
    [[nodiscard]] std::optional<Receipt> reserve(std::uint64_t bytes){
        std::lock_guard lock(gate_);
        if(bytes==0||bytes>cap_-used_)return std::nullopt;
        for(std::size_t i=0;i<N;++i){
            auto& e=entries_[i];
            if(e.charge!=0||e.generation==std::numeric_limits<std::uint64_t>::max())continue;
            Receipt r(this,i,e.generation,bytes);
            e.charge=bytes;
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
        if(e.charge==0||e.generation!=r.generation_||e.charge!=r.bytes_)return false;
        used_-=e.charge;
        e.charge=0;
        ++e.generation;
        return true;
    }
};
}
