#pragma once
#include "native_stdin_framer.hpp"
#include <optional>
#include <string_view>

namespace atto::io {
// Owner-lane handoff only: the authenticated descriptor broker must pair this
// framer with its own lease and physical ticket, and retain unread chunk tails.
// A stale completion never acknowledges or consumes the ready frame.
template<class LeaseHost>
std::optional<typename LeaseHost::Status> publish_stdin_frame(
    LeaseHost& host, typename LeaseHost::Physical ticket, NativeStdinFramer& framer) noexcept {
    if (!framer.has_record()) return std::nullopt;
    auto status = host.complete(ticket, std::optional<std::string_view>(framer.record()));
    if (status == LeaseHost::Status::Ok) framer.acknowledge();
    return status;
}
}
