#pragma once
#include "oreslang/runtime/NativeHttpExchange.hpp"
#include "oreslang/runtime/SourceActorStringIngress.h"
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oreslang::runtime {

using NativeHttpResponseHeaders = std::vector<std::pair<std::string, std::string>>;

struct NativeHttpTextResponse {
    int status = 0;
    std::string content_type;
    std::string body;
};

struct NativeHttpRequestView {
    std::string_view method;
    std::string_view target;
    std::string_view body;
};

enum class NativeHttpActorResult { rejected, invalid_body_text, completed };

// The adapter owns the complete request bytes until completion is reclaimed.
// The String handles live only in the DATA callback. A body read decodes the
// buffered bytes exactly once, and response values are published on success.
NativeHttpActorResult invoke_native_http_actor(
    OresNativeActorScheduler* scheduler, NativeHttpExchange& exchange,
    NativeHttpExchange::Token token, OresNativeActorLogicalFramesV1* frames,
    OresActorI64Heap* heap, OresActorTurn turn, OresSourceActorMessage receive,
    NativeHttpRequestView request,
    NativeHttpResponseHeaders& headers, std::int64_t* out,
    NativeHttpTextResponse* response = nullptr);

} // namespace oreslang::runtime

// Compiler-owned ABI. Output handles are published only after the exact turn
// claims the exchange. Neither handle is an HttpExchange or an address.
extern "C" int oreslang_source_actor_frame_http_claim(
    std::int64_t ticket, std::int64_t* method, std::int64_t* target) noexcept;
extern "C" int oreslang_source_actor_frame_http_set_header(
    std::int64_t name, std::int64_t value) noexcept;
extern "C" int oreslang_source_actor_frame_http_body_text(std::int64_t* out) noexcept;
extern "C" int oreslang_source_actor_frame_http_respond(
    std::int64_t status, std::int64_t content_type, std::int64_t body) noexcept;
