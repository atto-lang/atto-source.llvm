#pragma once
#include "SourceIdentityCodecV1.h"
#include <map>
#include <optional>

namespace atto::source_identity {
// Build-local, single-threaded compiler-host inventory. Site tokens are
// already resolved by the caller; the registry does not authenticate them.
class RegistryV1 final {
public:
    using Hash = Digest (*)(const Bytes&);
    RegistryV1(std::size_t maxEntries, std::size_t maxBytes, Hash hash)
        : maxEntries_(maxEntries), maxBytes_(maxBytes), hash_(hash) {
        if (!maxEntries || !maxBytes || !hash) invalidField();
    }
    RegistryV1(const RegistryV1&) = delete;
    RegistryV1& operator=(const RegistryV1&) = delete;
    RegistryV1(RegistryV1&&) = delete;
    RegistryV1& operator=(RegistryV1&&) = delete;

    Uuid admit(Domain domain, std::string_view packageId,
               const std::optional<std::string>& site, const std::vector<Field>& fields) {
        const bool labeled = domain == Domain::TraceLabel || domain == Domain::TraceLabelExplicit
            || domain == Domain::TraceLabelFile;
        if (labeled != site.has_value()) invalidField();
        if (site) validateText(*site);
        auto preimage = encode(domain, packageId, fields);
        const auto id = uuidFromDigest(hash_(preimage));
        const auto old = entries_.find(id);
        if (old != entries_.end()) {
            if (old->second.preimage != preimage) throw std::invalid_argument("source identity UUID collision");
            if (old->second.site != site) throw std::invalid_argument("duplicate labeled trace declaration");
            return id;
        }
        // Count retained payload bytes, not allocator overhead. This native
        // host budget is deliberately expressed in UTF-8 bytes.
        const auto available = maxBytes_ - bytes_;
        const auto siteBytes = site ? site->size() : 0;
        if (entries_.size() >= maxEntries_ || preimage.size() > available
                || siteBytes > available - preimage.size())
            throw std::invalid_argument("source identity inventory budget exhausted");
        const auto cost = preimage.size() + siteBytes;
        entries_.emplace(id, Entry{std::move(preimage), site});
        bytes_ += cost;
        return id;
    }
    std::size_t size() const { return entries_.size(); }
    std::size_t retainedPayloadBytes() const { return bytes_; }
private:
    struct Entry { Bytes preimage; std::optional<std::string> site; };
    const std::size_t maxEntries_, maxBytes_;
    const Hash hash_;
    std::map<Uuid, Entry> entries_;
    std::size_t bytes_ = 0;
};
} // namespace atto::source_identity
