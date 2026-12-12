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

// The adapter owns the validated UTF-8 request metadata until completion is
// reclaimed. String ticket and metadata handles live only in this synchronous
// DATA turn. Response headers and result are published only on success. The
// adapter settles the exchange and publishes the response after invocation.
bool invoke_native_http_actor(
    OresNativeActorScheduler* scheduler, NativeHttpExchange& exchange,
    NativeHttpExchange::Token token, OresNativeActorLogicalFramesV1* frames,
    OresActorI64Heap* heap, OresActorTurn turn, OresSourceActorMessage receive,
    std::string_view method, std::string_view target,
    NativeHttpResponseHeaders& headers, std::int64_t* out,
    NativeHttpTextResponse* response = nullptr);

} // namespace oreslang::runtime

// Compiler-owned ABI. Output handles are published only after the exact turn
// claims the exchange. Neither handle is an HttpExchange or an address.
extern "C" int oreslang_source_actor_frame_http_claim(
    std::int64_t ticket, std::int64_t* method, std::int64_t* target) noexcept;
extern "C" int oreslang_source_actor_frame_http_set_header(
    std::int64_t name, std::int64_t value) noexcept;
extern "C" int oreslang_source_actor_frame_http_respond(
    std::int64_t status, std::int64_t content_type, std::int64_t body) noexcept;
