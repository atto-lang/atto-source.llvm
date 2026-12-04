#pragma once
#include "SourceIdentityRegistryV1.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SHA256.h"

namespace atto::source_identity {
inline Digest llvmSha256(const Bytes& preimage) {
    llvm::SHA256 hash;
    hash.update(llvm::StringRef(reinterpret_cast<const char*>(preimage.data()),preimage.size()));
    const auto digest=hash.final();
    Digest bytes{};
    std::copy(digest.begin(),digest.end(),bytes.begin());
    return bytes;
}
inline Uuid generate(Domain domain, std::string_view packageId, const std::vector<Field>& fields) {
    return uuidFromDigest(llvmSha256(encode(domain,packageId,fields)));
}
// Compiler-facing inventory: fixed canonical digest, no injectable hash parameter.
class LlvmRegistryV1 final {
public:
    LlvmRegistryV1(std::size_t maxEntries, std::size_t maxBytes)
        : registry_(maxEntries, maxBytes, llvmSha256) {}
    Uuid admit(Domain domain, std::string_view packageId,
               const std::optional<std::string>& site, const std::vector<Field>& fields) {
        return registry_.admit(domain, packageId, site, fields);
    }
    std::size_t size() const { return registry_.size(); }
    std::size_t retainedPayloadBytes() const { return registry_.retainedPayloadBytes(); }
private:
    RegistryV1 registry_;
};
} // namespace atto::source_identity
