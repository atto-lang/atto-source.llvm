#pragma once
#include "SourceIdentityCodecV1.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SHA256.h"

namespace atto::source_identity {
inline Uuid generate(Domain domain, std::string_view packageId, const std::vector<Field>& fields) {
    const auto preimage=encode(domain,packageId,fields);
    llvm::SHA256 hash;
    hash.update(llvm::StringRef(reinterpret_cast<const char*>(preimage.data()),preimage.size()));
    const auto digest=hash.final();
    Digest bytes{};
    std::copy(digest.begin(),digest.end(),bytes.begin());
    return uuidFromDigest(bytes);
}
} // namespace atto::source_identity
