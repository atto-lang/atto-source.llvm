#pragma once
#include "oreslang/runtime/NativeHttpExchange.hpp"
#include "oreslang/runtime/SourceActorStringIngress.h"
#include <array>
#include <memory>
#include <string>
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include <string_view>
#include <utility>
#include <vector>

namespace oreslang::runtime {

using NativeHttpResponseHeaders = std::vector<std::pair<std::string, std::string>>;

struct NativeHttpTextResponse {
    int status = 0;
    std::string content_type;
    std::string body;
    bool end_actor_after_response = false;
};

struct NativeHttpRequestMetadata {
    std::vector<std::string> path;
    NativeHttpResponseHeaders headers, params, query;
    std::string operation_id, request_id, server_timing;
    std::int64_t pipeline_id = 0, contract_id = 0;
    std::uint64_t admitted_ns = 0, accept_ready_ns = 0, http_queued_ns = 0, move_to_claim_ns = 0;
};

struct NativeHttpRequestView {
    std::string_view method;
    std::string_view target;
    std::string_view body;
    const NativeHttpRequestMetadata* metadata = nullptr;
};

enum class NativeHttpActorResult { rejected, invalid_body_text, completed, suspended, response_suspended };

enum class NativeHttpFutureKind { none, body_text, response };

// These opaque capability tokens are retained only by one authenticated
// invocation. They cannot be borrowed from another actor's exchange.
struct NativeHttpSourceCapabilities {
    std::int64_t exchange = 0, future = 0, future_string = 0;
    NativeHttpFutureKind future_kind = NativeHttpFutureKind::none;
    bool future_awaited = false;
    bool response_published = false;
};

struct NativeHttpSuspension {
    NativeHttpExchange::Token token{};
    std::uint64_t execution_id = 0;
    NativeHttpRequestView request{};
    NativeHttpResponseHeaders headers;
    std::size_t header_bytes = 0;
    bool body_consumed = false;
    bool unary = false;
    bool awaiting_response = false;
    NativeHttpSourceCapabilities source{};
    std::array<std::int64_t, 32> locals{};
    std::uint32_t initialized = 0;
    std::uint64_t delay_ns = 0;
    std::int64_t resume_pc = 0;
    OresDetachedStringRegion* strings = nullptr;

    ~NativeHttpSuspension() { ores_string_region_detached_destroy(strings); }
    NativeHttpSuspension() = default;
    NativeHttpSuspension(const NativeHttpSuspension&) = delete;
    NativeHttpSuspension& operator=(const NativeHttpSuspension&) = delete;
};

// The adapter owns the complete request bytes until completion is reclaimed.
// The String handles live only in the DATA callback. A body read decodes the
// buffered bytes exactly once, and response values are published on success.
NativeHttpActorResult invoke_native_http_actor(
    OresNativeActorScheduler* scheduler, NativeHttpExchange& exchange,
    NativeHttpExchange::Token token, OresNativeActorLogicalFramesV1* frames,
    OresActorI64Heap* heap, OresActorTurn turn, OresSourceActorMessage receive,
    NativeHttpRequestView request,
    NativeHttpResponseHeaders& headers, std::int64_t* out,
    NativeHttpTextResponse* response = nullptr, bool unary = false,
    std::unique_ptr<NativeHttpSuspension>* pending = nullptr);

NativeHttpActorResult resume_native_http_actor(
    OresNativeActorScheduler* scheduler, NativeHttpExchange& exchange,
    OresNativeWakeTicket wake, OresNativeRetainedDataTicket retained,
    OresNativeActorLogicalFramesV1* frames, OresActorI64Heap* heap,
    OresActorTurn turn, OresSourceActorMessage resume,
    std::unique_ptr<NativeHttpSuspension>& pending,
    NativeHttpResponseHeaders& headers, std::int64_t* out,
    NativeHttpTextResponse* response);

} // namespace oreslang::runtime

// Compiler-owned ABI. Output handles are published only after the exact turn
// claims the exchange. Neither handle is an HttpExchange or an address.
extern "C" int oreslang_source_actor_frame_http_claim(
    std::int64_t ticket, std::int64_t* method, std::int64_t* target) noexcept;
// A typed unary request has an authenticated receive envelope, rather than
// a source-visible ticket. Its reply is staged and published only on success.
extern "C" int oreslang_source_actor_frame_http_claim_unary(
    std::int64_t* method, std::int64_t* target) noexcept;
extern "C" int oreslang_source_actor_frame_http_return(
    std::int64_t status, std::int64_t content_type, std::int64_t body) noexcept;

extern "C" int oreslang_source_actor_frame_http_set_header(
    std::int64_t name, std::int64_t value) noexcept;
extern "C" int oreslang_source_actor_frame_http_body_text(std::int64_t* out) noexcept;
extern "C" int oreslang_source_actor_frame_http_respond(
    std::int64_t status, std::int64_t content_type, std::int64_t body) noexcept;

// Compiler-owned terminal action recorded under the same authenticated DATA
// claim; the transport may execute it only on the matching response WAKE.
extern "C" int oreslang_source_actor_frame_http_end_after_response() noexcept;

// Compiler-lowered live locals and positive static continuation PC. No source
// program can access another receive's frame or suspend after staging a response.
extern "C" int oreslang_source_actor_frame_http_store_local(
    std::uint64_t index, std::int64_t value) noexcept;
extern "C" int oreslang_source_actor_frame_http_load_local(
    std::uint64_t index, std::int64_t* out) noexcept;
extern "C" int oreslang_source_actor_frame_http_suspend_timer(
    std::uint64_t delay_ns, std::int64_t resume_pc) noexcept;
