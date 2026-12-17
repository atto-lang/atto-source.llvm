#pragma once
#include "PhysicalReservationLedgerV1.hpp"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>

namespace atto_reservation_v1 {
// Trusted host backing owner. No borrowed pointers escape. External synchronization
// is required for access to a single owner. No GPU loans or guest authority.
struct AlignedBacking {
    static void* allocate(std::size_t bytes, std::size_t alignment) {
        return ::operator new(bytes, std::align_val_t(alignment));
    }
    static void release(void* p, std::size_t alignment) noexcept {
        ::operator delete(p, std::align_val_t(alignment));
    }
};
template<std::size_t N, class Backing = AlignedBacking>
class OwnedReservation final {
    using L = Ledger<N>;
    std::shared_ptr<L> ledger_;
    typename L::Receipt receipt_;
    void* data_;
    std::size_t bytes_, alignment_;
    OwnedReservation(std::shared_ptr<L> ledger, typename L::Receipt&& receipt,
                     void* data, std::size_t bytes, std::size_t alignment) noexcept
        : ledger_(std::move(ledger)), receipt_(std::move(receipt)), data_(data),
          bytes_(bytes), alignment_(alignment) {}
public:
    OwnedReservation(const OwnedReservation&) = delete;
    OwnedReservation& operator=(const OwnedReservation&) = delete;
    ~OwnedReservation() noexcept {
        Backing::release(data_, alignment_);
        if (!ledger_->acknowledge_reclaim(receipt_)) std::terminate();
    }
    // The trusted backing policy must either return a valid block or throw,
    // and release must complete synchronously without throwing.
    static std::unique_ptr<OwnedReservation> make(std::shared_ptr<L> ledger,
            std::uint64_t charged, std::uint64_t reserved, std::size_t alignment) {
        if (!ledger || charged == 0 || reserved < charged ||
            reserved > std::numeric_limits<std::size_t>::max() || alignment == 0 ||
            alignment > 4096 || (alignment & (alignment-1)) || reserved % alignment)
            return {};
        alignment = std::max(alignment, alignof(std::max_align_t));
        auto receipt = ledger->reserve(charged, reserved);
        if (!receipt) return {};
        void* data = nullptr;
        try {
            data = Backing::allocate(static_cast<std::size_t>(reserved), alignment);
            if (!data) throw std::bad_alloc();
            std::memset(data, 0, static_cast<std::size_t>(reserved));
            return std::unique_ptr<OwnedReservation>(new OwnedReservation(
                ledger, std::move(*receipt), data, static_cast<std::size_t>(reserved), alignment));
        } catch (...) {
            if (data) Backing::release(data, alignment);
            if (!ledger->acknowledge_reclaim(*receipt)) std::terminate();
            throw;
        }
    }
    std::size_t size() const noexcept { return bytes_; }
    bool is_aligned() const noexcept { return reinterpret_cast<std::uintptr_t>(data_) % alignment_ == 0; }
    std::byte read(std::size_t offset) const {
        if (offset >= bytes_) throw std::out_of_range("backing offset");
        return static_cast<const std::byte*>(data_)[offset];
    }
    void write(std::size_t offset, std::byte value) {
        if (offset >= bytes_) throw std::out_of_range("backing offset");
        static_cast<std::byte*>(data_)[offset] = value;
    }
};
} // namespace atto_reservation_v1
