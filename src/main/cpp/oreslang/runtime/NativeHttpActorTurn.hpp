#pragma once
#include "oreslang/runtime/NativeHttpExchange.hpp"
#include "oreslang/runtime/NativeHttpClientV1.hpp"
#include "oreslang/runtime/NativeHttpProxyV1.hpp"
#include "oreslang/runtime/NativeSourceHttpClientV1.h"
#include "oreslang/runtime/NativeRecordRegion.h"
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

enum class NativeHttpWireAction { fixed, stream_start, stream_chunk, stream_finish, abort };

struct NativeHttpTextResponse {
    int status = 0;
    std::string content_type;
    std::string body;
    bool end_actor_after_response = false;
    NativeHttpWireAction action = NativeHttpWireAction::fixed;
};

struct NativeHttpRequestMetadata {
    std::vector<std::string> path;
    NativeHttpResponseHeaders headers, params, query;
    std::string operation_id, request_id;
    std::int64_t pipeline_id = 0, contract_id = 0;
    std::uint64_t admitted_ns = 0, accept_ready_ns = 0, http_queued_ns = 0, move_to_claim_ns = 0;
    std::uint64_t mailbox_admitted_ns = 0;
    bool measure_timing = false, timing_measured = false;
    http_client::Pool* client_pool = nullptr;
    http_client::Downstream downstream;
};

struct NativeHttpRequestView {
    std::string_view method;
    std::string_view target;
    std::string_view body;
    NativeHttpRequestMetadata* metadata = nullptr;
};

enum class NativeHttpActorResult { rejected, invalid_body_text, completed, suspended, response_suspended };

enum class NativeHttpFutureKind { none, body_text, body_bytes, response, stream, client_request, client_read, client_close,
    // The runtime writes the whole response: relay, relay_response or tunnel.
    client_transfer };

// These opaque capability tokens are retained only by one authenticated
// invocation. They cannot be borrowed from another actor's exchange.
struct NativeHttpSourceCapabilities {
    std::int64_t exchange = 0, future = 0, future_string = 0;
    NativeHttpFutureKind future_kind = NativeHttpFutureKind::none;
    bool future_awaited = false;
    bool future_wire_ready = false;
    bool response_published = false, streaming = false;
    bool output_ready = false;
    std::size_t body_cursor = 0, chunk_start = 0, chunk_size = 0;
};

struct NativeHttpInvocationResources {
    std::unique_ptr<http_client::Exchange> client;
    std::int64_t response_handle = 0, body_handle = 0;
    bool response_closed = false, body_closed = false, client_ready = false;
    std::optional<http_client::Error> client_error;
    // Declared after `client`, which a relay reads from.
    std::unique_ptr<http_client::Transfer> transfer;
    std::vector<std::uint8_t> client_bytes, byte_staging;
    std::size_t read_limit = 0;
    void* storage = nullptr;
    std::uint64_t storage_size = 0, storage_alignment = 0;
    OresSourceHttpInvocationRetireV1 retire_storage = nullptr;
    OresRecordRegionRootHolder* records = nullptr;
    bool records_attached = false;
    ~NativeHttpInvocationResources();
    bool attach_records();
    bool detach_records();
    bool retire();
    http_client::Progress advance(NativeHttpFutureKind kind, bool io_failed = false);
};

struct NativeHttpSuspension {
    NativeHttpExchange::Token token{};
    std::uint64_t execution_id = 0;
    NativeHttpRequestView request{};
    NativeHttpResponseHeaders headers;
    std::size_t header_bytes = 0;
    bool body_consumed = false;
    bool unary = false;
    bool awaiting_response = false, wire_final = true, cooperate = false;
    int output_channel = 0;
    std::string output_text;
    NativeHttpSourceCapabilities source{};
    std::array<std::int64_t, 32> locals{};
    std::uint32_t initialized = 0;
    std::uint64_t delay_ns = 0;
    std::int64_t resume_pc = 0;
    OresDetachedStringRegion* strings = nullptr;
    std::unique_ptr<NativeHttpInvocationResources> resources;

    ~NativeHttpSuspension() { ores_string_region_detached_destroy(strings); }
    bool client_waiting() const noexcept;
    http_client::Wait client_wait() const noexcept;
    http_client::Progress advance_client(bool io_failed = false);
    bool arm_client_pool(OresNativeActorScheduler*, OresNativeWakeTicket);
    // Ends a parked client operation that will not be resumed. A response that
    // is already partly on the wire is cut off, never completed.
    void cancel_client();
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
extern "C" int oreslang_source_actor_frame_http_suspend_cooperate(std::int64_t resume_pc) noexcept;
