#pragma once
#include "oreslang/runtime/NativeSourceHttpSupervisorV1.h"
#include "oreslang/runtime/SourceActorStringIngress.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <vector>
namespace oreslang::runtime {
// The actors of a compiled HTTP guest: the program itself or a loaded image.
// Throws std::invalid_argument unless the whole inventory is valid.
inline std::vector<OresSourceHttpActorDescriptorV1> read_http_actor_descriptors(
        std::uint64_t (*counter)(), std::int32_t (*describe)(std::uint64_t, std::uint64_t, OresSourceHttpActorDescriptorV1*)) {
    const auto count = counter();
    if (count > 128) throw std::invalid_argument("HTTP actor descriptor inventory exceeds bound");
    std::vector<OresSourceHttpActorDescriptorV1> result;
    result.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        OresSourceHttpActorDescriptorV1 descriptor{};
        if (describe(i, sizeof descriptor, &descriptor) != 1
                || descriptor.abi_version != ORES_SOURCE_HTTP_ACTOR_ABI_V1
                || descriptor.struct_size != sizeof descriptor || !descriptor.name_utf8
                || !descriptor.name_bytes || descriptor.name_bytes > 256
                || !descriptor.init || !descriptor.receive_string || descriptor.heap_slots > 64
                || descriptor.execution_domain > ORES_SOURCE_HTTP_ISOLATED
                || descriptor.unary > ORES_SOURCE_HTTP_UNARY || descriptor.receive_mode > ORES_SOURCE_HTTP_SERIAL
                || descriptor.terminal > 1 || (descriptor.unary && descriptor.terminal))
            throw std::invalid_argument("invalid compiled HTTP actor descriptor");
        std::string_view name(descriptor.name_utf8, static_cast<std::size_t>(descriptor.name_bytes));
        if (!ores_source_actor_string_valid_utf8(name.data(), name.size())
                || name.find('\0') != std::string_view::npos
                || std::any_of(name.begin(), name.end(), [](unsigned char c) { return c <= 32 || c == 127; }))
            throw std::invalid_argument("invalid qualified HTTP actor name");
        for (const auto& prior : result)
            if (std::string_view(prior.name_utf8, prior.name_bytes) == name)
                throw std::invalid_argument("duplicate HTTP actor descriptor name");
        result.push_back(descriptor);
    }
    return result;
}
} // namespace oreslang::runtime
