#pragma once
#include "NativeSourceBytesV1.hpp"
#include "NativeSourceRecursiveTransferV2.h"
#include <string>
#include <vector>

namespace ores::source_transfer {
/* A scheduler-owned bounded value. No invocation pointer, record handle or
 * array token survives freeze. Thaw allocates only in the recipient owner. */
struct FrozenValue {
    int64_t scalar = 0;
    std::string text;
    source_bytes::Storage bytes;
    int64_t source_bytes_handle = 0;
    bool channel = false; // `scalar` is the handle of a channel
    std::vector<FrozenValue> children;
};
/* Channel endpoints are scoped, typed shared capabilities. Only the host
 * owning the source/destination task can validate and grant them. */
struct CapabilityAccess {
    const void *context = nullptr;
    bool (*channel)(const void *, int64_t, const OresSourceValueLayoutV2 &, bool importing) = nullptr;
    bool (*future)(const void *, int64_t, bool importing) = nullptr;
};
bool valid_layout(const OresSourceValueLayoutV2 &layout);
bool same_layout(const OresSourceValueLayoutV2 &left, const OresSourceValueLayoutV2 &right);
bool consume_moved_bytes(FrozenValue &value);
bool freeze_owned(const OresSourceValueLayoutV2 &layout, const OresSourceValueAccessV2 *access, int64_t value,
                  FrozenValue &out, const CapabilityAccess *capabilities = nullptr);
bool freeze(const OresSourceValueLayoutV2 &layout, const OresSourceValueAccessV2 *access, int64_t value,
            FrozenValue &out, const CapabilityAccess *capabilities = nullptr);
bool thaw(const OresSourceValueLayoutV2 &layout, const OresSourceValueAccessV2 *access, const FrozenValue &value,
          int64_t &out, const CapabilityAccess *capabilities = nullptr);
} // namespace ores::source_transfer
