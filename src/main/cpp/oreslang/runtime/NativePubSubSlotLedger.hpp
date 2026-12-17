#pragma once
#include <algorithm>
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
    struct ByteChange { Receipt receipt; std::size_t expected; std::size_t replacement; std::uint64_t version; };
    struct Usage { std::size_t slots; std::size_t bytes; };
    NativePubSubSlotLedger(std::size_t actor_limit, std::size_t slot_limit,
            std::size_t byte_limit = std::numeric_limits<std::size_t>::max(),
            std::uint64_t revision_limit = std::numeric_limits<std::uint64_t>::max())
        : actor_limit_(actor_limit), slot_limit_(slot_limit), byte_limit_(byte_limit), revision_limit_(revision_limit), domain_(make_owner()) {
        if (!actor_limit || !slot_limit || !byte_limit || !revision_limit) throw std::invalid_argument("invalid resource limits");
    }
    Receipt reserve(const Owner& owner, std::uint64_t actor, std::uint64_t generation, std::size_t slots) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!owner || !actor || !generation || !slots) throw std::invalid_argument("invalid slot reservation");
        if (slots > slot_limit_ - used_) throw std::logic_error("slot quota exceeded");
        const Key key{actor,generation};
        auto count = counts_.find(key);
        if (count != counts_.end() && count->second >= actor_limit_) throw std::logic_error("actor quota exceeded");
        if (next_ == std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("receipt exhausted");
        auto inserted = entries_.emplace(next_, Entry{owner,key,slots,0,0});
        if (!inserted.second) throw std::logic_error("duplicate receipt identity");
        try {
            if (count == counts_.end()) count = counts_.emplace(key,0).first;
        } catch (...) { entries_.erase(inserted.first); throw; }
        ++count->second;
        used_ += slots;
        return Receipt(domain_,next_++);
    }
    // Caller owns the change array exclusively. Sort it before acquiring the
    // ledger lock; validate every exact receipt and expected amount before commit.
    // False means rejection and no resource mutation. The array may be reordered.
    bool try_replace_bytes(const Owner& owner, ByteChange* changes, std::size_t n) {
        if (!owner || (n && !changes)) return false;
        if (!n) return true;
        std::sort(changes, changes+n, [](const ByteChange& a,const ByteChange& b) {
            return a.receipt.id_ < b.receipt.id_;
        });
        std::lock_guard<std::mutex> guard(mutex_);
        std::size_t removed=0, added=0;
        for(std::size_t i=0;i<n;++i) {
            const auto& c=changes[i];
            if(c.receipt.domain_!=domain_ || (i && c.receipt.id_==changes[i-1].receipt.id_)) return false;
            auto e=entries_.find(c.receipt.id_);
            if(e==entries_.end() || e->second.owner!=owner || e->second.bytes!=c.expected ||
                    e->second.version!=c.version || e->second.version>=revision_limit_) return false;
            if(c.expected>bytes_-removed || c.replacement>byte_limit_-added) return false;
            removed+=c.expected;
            added+=c.replacement;
        }
        if(added>byte_limit_-(bytes_-removed)) return false;
        for(std::size_t i=0;i<n;++i) {
            auto& entry=entries_.find(changes[i].receipt.id_)->second;
            entry.bytes=changes[i].replacement;
            ++entry.version;
        }
        bytes_=bytes_-removed+added;
        return true;
    }
    bool release(const Owner& owner, const Receipt& receipt) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!owner || receipt.domain_ != domain_) return false;
        auto it = entries_.find(receipt.id_);
        if (it == entries_.end() || it->second.owner != owner) return false;
        auto count = counts_.find(it->second.key);
        if (count == counts_.end() || !count->second || it->second.slots > used_ || it->second.bytes > bytes_)
            throw std::logic_error("resource invariant");
        used_ -= it->second.slots;
        bytes_ -= it->second.bytes;
        if (--count->second == 0) counts_.erase(count);
        entries_.erase(it);
        return true;
    }
    Usage usage() const { std::lock_guard<std::mutex> guard(mutex_); return {used_,bytes_}; }
    std::size_t used() const { return usage().slots; }
private:
    using Key = std::pair<std::uint64_t,std::uint64_t>;
    struct Entry { Owner owner; Key key; std::size_t slots,bytes; std::uint64_t version; };
    const std::size_t actor_limit_,slot_limit_,byte_limit_;
    const std::uint64_t revision_limit_;
    const Owner domain_;
    mutable std::mutex mutex_;
    std::map<Key,std::size_t> counts_;
    std::map<std::uint64_t,Entry> entries_;
    std::uint64_t next_ = 1;
    std::size_t used_ = 0, bytes_ = 0;
};
} // namespace oreslang::runtime::detail
