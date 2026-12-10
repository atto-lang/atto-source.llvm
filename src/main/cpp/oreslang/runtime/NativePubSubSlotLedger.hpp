#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace oreslang::runtime::detail {
class NativePubSubSlotLedger final {
public:
    using Owner = std::shared_ptr<const int>;
    static Owner make_owner() { return std::make_shared<const int>(0); }
    class Receipt {
        friend class NativePubSubSlotLedger;
        Owner domain_;
        std::uint64_t id_ = 0;
        Receipt(Owner domain, std::uint64_t id) noexcept : domain_(std::move(domain)), id_(id) {}
    public:
        Receipt() = default;
    };
    NativePubSubSlotLedger(std::size_t actor_limit, std::size_t slot_limit)
        : actor_limit_(actor_limit), slot_limit_(slot_limit), domain_(make_owner()) {
        if (!actor_limit || !slot_limit) throw std::invalid_argument("invalid slot limits");
    }
    Receipt reserve(const Owner& owner, std::uint64_t actor, std::uint64_t generation, std::size_t slots) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!owner || !actor || !generation || !slots) throw std::invalid_argument("invalid slot reservation");
        if (slots > slot_limit_ - used_) throw std::logic_error("slot quota exceeded");
        const Key key{actor,generation};
        auto count = counts_.find(key);
        if (count != counts_.end() && count->second >= actor_limit_) throw std::logic_error("actor quota exceeded");
        if (next_ == std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("receipt exhausted");
        auto inserted = entries_.emplace(next_, Entry{owner,key,slots});
        if (!inserted.second) throw std::logic_error("duplicate receipt identity");
        try {
            if (count == counts_.end()) count = counts_.emplace(key,0).first;
        } catch (...) { entries_.erase(inserted.first); throw; }
        ++count->second;
        used_ += slots;
        return Receipt(domain_,next_++);
    }
    bool release(const Owner& owner, const Receipt& receipt) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!owner || receipt.domain_ != domain_) return false;
        auto it = entries_.find(receipt.id_);
        if (it == entries_.end() || it->second.owner != owner) return false;
        auto count = counts_.find(it->second.key);
        if (count == counts_.end() || !count->second || it->second.slots > used_) throw std::logic_error("slot invariant");
        used_ -= it->second.slots;
        if (--count->second == 0) counts_.erase(count);
        entries_.erase(it);
        return true;
    }
    std::size_t used() const { std::lock_guard<std::mutex> guard(mutex_); return used_; }
private:
    using Key = std::pair<std::uint64_t,std::uint64_t>;
    struct Entry { Owner owner; Key key; std::size_t slots; };
    const std::size_t actor_limit_,slot_limit_;
    const Owner domain_;
    mutable std::mutex mutex_;
    std::map<Key,std::size_t> counts_;
    std::map<std::uint64_t,Entry> entries_;
    std::uint64_t next_ = 1;
    std::size_t used_ = 0;
};
} // namespace oreslang::runtime::detail
