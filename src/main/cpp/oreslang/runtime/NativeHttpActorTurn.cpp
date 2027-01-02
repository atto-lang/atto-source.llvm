#include "oreslang/runtime/NativeHttpActorTurn.hpp"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include <algorithm>
#include <atomic>
#include "oreslang/runtime/NativeSourceHttpOperationsV1.h"
#include <array>
#include <charconv>
#include <cstring>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <type_traits>

using oreslang::runtime::NativeHttpExchange;
using oreslang::runtime::NativeHttpResponseHeaders;
using oreslang::runtime::NativeHttpWireAction;

namespace {
struct HttpActorTurn {
    OresNativeActorScheduler* scheduler;
    NativeHttpExchange& exchange;
    NativeHttpExchange::Token token;
    std::uint64_t sequence;
    std::string_view ticket;
    oreslang::runtime::NativeHttpRequestView request;
    bool claimed = false;
    bool body_consumed = false;
    bool invalid_body_text = false;
    NativeHttpResponseHeaders headers{};
    std::size_t header_bytes = 0;
    bool accepts_response = false;
    bool unary = false;
    oreslang::runtime::NativeHttpTextResponse response{};
    bool can_suspend = false, resuming = false;
    bool awaiting_response = false, cooperate = false;
    int output_channel = 0;
    std::string output_text{};
    oreslang::runtime::NativeHttpSourceCapabilities source{};
    std::unique_ptr<oreslang::runtime::NativeHttpInvocationResources> resources{};
    std::int64_t unary_response_handle = 0;
    oreslang::runtime::NativeHttpTextResponse unary_response{};
    OresNativeWakeTicket wake{};
    OresNativeRetainedDataTicket retained{};
    std::array<std::int64_t, 32> locals{};
    std::uint32_t initialized = 0;
    std::uint64_t delay_ns = 0;
    std::int64_t resume_pc = 0;
    std::uint64_t execution_id = 0;
};

thread_local HttpActorTurn* current_turn;

struct HttpActorTurnScope {
    explicit HttpActorTurnScope(HttpActorTurn& turn) { current_turn = &turn; }
    ~HttpActorTurnScope() { current_turn = nullptr; }
};

HttpActorTurn* authenticated_turn() noexcept {
    auto* turn = current_turn;
    if (!turn) return nullptr;
    if (turn->resuming) {
        if (!ores_native_actor_scheduler_is_current_wake(turn->scheduler, turn->wake)
                || !ores_native_actor_scheduler_is_current_retained_data(turn->scheduler, turn->retained))
            return nullptr;
    } else {
        std::uint64_t sequence = 0;
        if (!ores_native_actor_scheduler_current_data_mail_sequence(
                turn->scheduler, turn->token.actor, &sequence) || sequence != turn->sequence)
            return nullptr;
    }
    return turn;
}

bool header_name_byte(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}

bool transport_header(std::string_view name) noexcept {
    constexpr std::array<std::string_view, 8> fields{
        "connection", "content-length", "keep-alive", "proxy-connection",
        "te", "trailer", "transfer-encoding", "upgrade"};
    return std::find(fields.begin(), fields.end(), name) != fields.end();
}

bool valid_header_value(std::string_view value) noexcept {
    return std::none_of(value.begin(), value.end(),
        [](unsigned char c) { return (c < 32 && c != '\t') || c == 127; });
}
} // namespace

namespace oreslang::runtime {
NativeHttpInvocationResources::~NativeHttpInvocationResources() { (void)retire(); }
bool NativeHttpInvocationResources::attach_records() {
    if (!records) return true;
    if (records_attached || !ores_record_region_root_attach(records)) return false;
    records_attached = true;
    return true;
}
bool NativeHttpInvocationResources::detach_records() {
    if (!records_attached) return true;
    if (!ores_record_region_root_detach(records)) return false;
    records_attached = false;
    return true;
}
bool NativeHttpInvocationResources::retire() {
    bool success = true;
    transfer.reset();
    client.reset();
    if (storage) {
        if (retire_storage && retire_storage(storage) != ORES_HTTP_OK) success = false;
        std::free(storage);
        storage = nullptr;
    }
    if (records) {
        if (!detach_records() || !ores_record_region_root_drop(records)) success = false;
        records = nullptr;
    }
    return success;
}
http_client::Progress NativeHttpInvocationResources::advance(NativeHttpFutureKind kind, bool io_failed) {
    using namespace http_client;
    if (client_ready) return client_error ? Progress::failed : Progress::ready;
    if (kind == NativeHttpFutureKind::client_transfer) {
        if (!transfer) return Progress::failed;
        const auto result = io_failed ? transfer->fail(ErrorKind::transport, "HTTP transfer readiness failed") : transfer->step();
        if (result == Progress::parked) return result;
        if (result == Progress::failed) client_error = transfer->error();
        transfer.reset();
        client_ready = true;
        return result;
    }
    if (!client) return Progress::failed;
    if (io_failed) {
        client_error = Error{monotonic_ns() >= client->wait().deadline ? ErrorKind::timeout : ErrorKind::transport,
                             "HTTP origin readiness failed"};
        (void)client->close();
        client_ready = true;
        return Progress::failed;
    }
    Progress result = Progress::ready;
    if (kind == NativeHttpFutureKind::client_request)
        result = client->advance_headers();
    else if (kind == NativeHttpFutureKind::client_read) {
        while (client_bytes.size() < read_limit) {
            std::vector<std::uint8_t> part;
            result = client->read_chunk(read_limit - client_bytes.size(), part);
            if (result != Progress::ready || part.empty()) break;
            client_bytes.insert(client_bytes.end(), part.begin(), part.end());
        }
    }
    if (result == Progress::failed) { client_error = client->error(); client_bytes.clear(); }
    client_ready = result != Progress::parked;
    return result;
}
bool NativeHttpSuspension::client_waiting() const noexcept {
    return resources && !resources->client_ready &&
        (source.future_kind == NativeHttpFutureKind::client_request || source.future_kind == NativeHttpFutureKind::client_read
            || source.future_kind == NativeHttpFutureKind::client_transfer);
}
http_client::Wait NativeHttpSuspension::client_wait() const noexcept {
    if (!client_waiting()) return {};
    return resources->transfer ? resources->transfer->wait() : resources->client->wait();
}
http_client::Progress NativeHttpSuspension::advance_client(bool io_failed) {
    return resources->advance(source.future_kind, io_failed);
}
bool NativeHttpSuspension::arm_client_pool(OresNativeActorScheduler* scheduler, OresNativeWakeTicket ticket) {
    return client_waiting() && (resources->transfer ? resources->transfer->watch(scheduler, ticket)
        : resources->client->arm_reactor_wait(scheduler, ticket));
}
void NativeHttpSuspension::cancel_client() {
    if (resources && resources->transfer)
        (void)resources->transfer->fail(http_client::ErrorKind::transport, "HTTP transfer cancelled");
}
} // namespace oreslang::runtime

static oreslang::runtime::NativeHttpActorResult finish_active(
        HttpActorTurn& active, bool invoked, std::int64_t result, bool owns_region,
        oreslang::runtime::NativeHttpResponseHeaders& headers, std::int64_t* out,
        oreslang::runtime::NativeHttpTextResponse* response,
        std::unique_ptr<oreslang::runtime::NativeHttpSuspension>* pending) {
    using oreslang::runtime::NativeHttpActorResult;
    using oreslang::runtime::NativeHttpSuspension;
    if (active.resume_pc && invoked && active.claimed && !active.invalid_body_text
            && (!active.response.status || active.awaiting_response) && !result && owns_region && pending
            && (!active.awaiting_response || (response && active.response.status))) {
        auto suspended = std::unique_ptr<NativeHttpSuspension>(new (std::nothrow) NativeHttpSuspension);
        if (suspended) {
            // Source actor bodies and typed nominal helpers can construct more
            // live Strings than the original single-scalar fixture. Keep a
            // finite per-receive suspension budget and preserve the legacy limit.
            const std::size_t byte_budget = active.request.metadata ? 8u * 1024 * 1024 : 65536;
            const std::size_t handle_budget = active.request.metadata ? 8192 : 128;
            if (!active.resources || active.resources->detach_records())
                suspended->strings = ores_string_region_detach(byte_budget, handle_budget);
            if (suspended->strings) {
                suspended->token = active.token;
                suspended->execution_id = active.execution_id;
                suspended->request = active.request;
                if (active.awaiting_response) {
                    headers = std::move(active.headers);
                    *response = std::move(active.response);
                }
                suspended->headers = std::move(active.headers);
                suspended->header_bytes = active.header_bytes;
                suspended->body_consumed = active.body_consumed;
                suspended->unary = active.unary;
                suspended->source = active.source;
                suspended->resources = std::move(active.resources);
                suspended->awaiting_response = active.awaiting_response;
                suspended->cooperate = active.cooperate;
                suspended->output_channel = active.output_channel;
                suspended->output_text = std::move(active.output_text);
                suspended->wire_final = !active.awaiting_response || response->action == NativeHttpWireAction::fixed
                    || response->action == NativeHttpWireAction::stream_finish || response->action == NativeHttpWireAction::abort;
                suspended->locals = active.locals;
                suspended->initialized = active.initialized;
                suspended->delay_ns = active.delay_ns;
                suspended->resume_pc = active.resume_pc;
                *pending = std::move(suspended);
                *out = 0;
                return active.awaiting_response ? NativeHttpActorResult::response_suspended : NativeHttpActorResult::suspended;
            }
        }
    }
    if (active.resources && !active.resources->retire()) invoked = false;
    if (owns_region && ores_string_region_end()) invoked = false;
    if (active.invalid_body_text) return NativeHttpActorResult::invalid_body_text;
    if (!invoked || !active.claimed || active.resume_pc || (active.unary && !active.response.status)
            || active.source.future || active.source.output_ready || (active.source.streaming && !active.source.response_published && !active.response.status))
        return NativeHttpActorResult::rejected;
    if (!active.source.response_published) headers = std::move(active.headers);
    if (response) *response = std::move(active.response);
    *out = result;
    return NativeHttpActorResult::completed;
}

oreslang::runtime::NativeHttpActorResult oreslang::runtime::invoke_native_http_actor(
        OresNativeActorScheduler* scheduler, NativeHttpExchange& exchange,
        NativeHttpExchange::Token token, OresNativeActorLogicalFramesV1* frames,
        OresActorI64Heap* heap, OresActorTurn turn, OresSourceActorMessage receive,
        NativeHttpRequestView request,
        NativeHttpResponseHeaders& headers, std::int64_t* out, NativeHttpTextResponse* response,
        bool unary, std::unique_ptr<NativeHttpSuspension>* pending) {
    std::uint64_t sequence = 0;
    if (!out || (unary && !response) || (pending && *pending) || current_turn || request.method.empty() || request.target.empty() ||
            request.method.size() > ORES_SOURCE_ACTOR_STRING_MAX_BYTES ||
            request.target.size() > ORES_SOURCE_ACTOR_STRING_MAX_BYTES ||
            request.body.size() > (request.metadata ? 16u * 1024 * 1024 : static_cast<unsigned>(ORES_SOURCE_ACTOR_STRING_MAX_BYTES)) ||
            !ores_native_actor_scheduler_current_data_mail_sequence(scheduler, token.actor, &sequence))
        return NativeHttpActorResult::rejected;

    OresNativeExecutionContext context{};
    if (!ores_native_actor_scheduler_current_execution_context(scheduler, &context))
        return NativeHttpActorResult::rejected;
    const std::array<std::uint64_t, 4> identity{
        token.actor.scheduler_domain, token.actor.actor_slot, token.actor.generation, sequence};
    std::array<char, 4 * 16 + 3> ticket{};
    auto* end = ticket.data();
    for (std::size_t i = 0; i < identity.size(); ++i) {
        if (i) *end++ = '.';
        end = std::to_chars(end, ticket.data() + ticket.size(), identity[i], 16).ptr;
    }
    HttpActorTurn active{scheduler, exchange, token, sequence,
        std::string_view(ticket.data(), static_cast<std::size_t>(end - ticket.data())), request};
    try {
        if (request.metadata) {
            if (headers.size() > 32) return NativeHttpActorResult::rejected;
            for (const auto& [name, value] : headers) {
                if (name.empty() || name.size() > 128 || value.size() > 4096 || transport_header(name)
                        || !std::all_of(name.begin(), name.end(), header_name_byte) || !valid_header_value(value)
                        || std::any_of(name.begin(), name.end(), [](unsigned char c) { return c >= 'A' && c <= 'Z'; }))
                    return NativeHttpActorResult::rejected;
                active.header_bytes += name.size() + value.size() + 4;
            }
            if (active.header_bytes > 8192) return NativeHttpActorResult::rejected;
            active.headers = headers;
        }
    } catch (const std::bad_alloc&) {
        return NativeHttpActorResult::rejected;
    }
    active.accepts_response = response != nullptr;
    active.unary = unary;
    active.can_suspend = pending != nullptr;
    active.execution_id = context.id.execution;
    const HttpActorTurnScope scope(active);
    std::int64_t result = 0;
    if (!pending) {
        const bool invoked = oreslang_source_actor_frame_invoke_string(scheduler, token.actor, frames,
            heap, turn, receive, active.ticket.data(), active.ticket.size(), &result);
        return finish_active(active, invoked, result, false, headers, out, response, pending);
    }
    if (ores_string_region_begin(0)) return NativeHttpActorResult::rejected;
    const auto handle = ores_string_literal(active.ticket.data(), active.ticket.size());
    const bool invoked = handle && oreslang_source_actor_frame_invoke_string_handle(
        scheduler, token.actor, frames, heap, turn, receive, handle, &result);
    return finish_active(active, invoked, result, true, headers, out, response, pending);
}

oreslang::runtime::NativeHttpActorResult oreslang::runtime::resume_native_http_actor(
        OresNativeActorScheduler* scheduler, NativeHttpExchange& exchange,
        OresNativeWakeTicket wake, OresNativeRetainedDataTicket retained,
        OresNativeActorLogicalFramesV1* frames, OresActorI64Heap* heap,
        OresActorTurn turn, OresSourceActorMessage resume,
        std::unique_ptr<NativeHttpSuspension>& pending,
        NativeHttpResponseHeaders& headers, std::int64_t* out,
        NativeHttpTextResponse* response) {
    const auto current_token = exchange.token();
    if (!pending || !resume || !out || !response || current_turn
            || pending->execution_id != retained.execution_id
            || pending->token.generation != current_token.generation
            || pending->token.actor.scheduler_domain != current_token.actor.scheduler_domain
            || pending->token.actor.actor_slot != current_token.actor.actor_slot
            || pending->token.actor.generation != current_token.actor.generation
            || pending->token.actor.scheduler_domain != retained.actor.scheduler_domain
            || pending->token.actor.actor_slot != retained.actor.actor_slot
            || pending->token.actor.generation != retained.actor.generation
            || !ores_native_actor_scheduler_is_current_wake(scheduler, wake)
            || !ores_native_actor_scheduler_is_current_retained_data(scheduler, retained)
            || !ores_string_region_attach(&pending->strings))
        return NativeHttpActorResult::rejected;
    const auto pc = pending->resume_pc;
    HttpActorTurn active{scheduler, exchange, pending->token, 0, {}, pending->request};
    active.resuming = active.can_suspend = active.accepts_response = active.claimed = true;
    active.execution_id = pending->execution_id;
    active.wake = wake;
    active.retained = retained;
    active.body_consumed = pending->body_consumed;
    active.unary = pending->unary;
    active.source = pending->source;
    active.resources = std::move(pending->resources);
    if (active.resources && !active.resources->attach_records()) {
        (void)ores_string_region_end();
        return NativeHttpActorResult::rejected;
    }
    if (pending->output_channel) active.source.output_ready = true;
    if (pending->awaiting_response) {
        active.source.future_wire_ready = true;
        if (pending->wire_final) active.source.response_published = true;
        else active.source.streaming = true;
    }
    if (pending->request.metadata && pending->request.metadata->downstream.finished)
        active.source.response_published = true;
    active.headers = std::move(pending->headers);
    active.header_bytes = pending->header_bytes;
    active.locals = pending->locals;
    active.initialized = pending->initialized;
    const HttpActorTurnScope scope(active);
    std::int64_t result = 0;
    const bool invoked = oreslang_source_actor_frame_invoke_http_resume(
        scheduler, active.token.actor, wake, retained, frames, heap, turn, resume, pc, &result);
    const auto outcome = finish_active(active, invoked, result, true, headers, out, response, &pending);
    if (outcome != NativeHttpActorResult::suspended && outcome != NativeHttpActorResult::response_suspended) pending.reset();
    return outcome;
}

static int claim_request(HttpActorTurn* turn, std::int64_t* method,
                         std::int64_t* target) noexcept {
    if (turn->claimed || !method || !target || method == target)
        return 0;
    const auto method_handle = ores_string_literal(turn->request.method.data(), turn->request.method.size());
    const auto target_handle = ores_string_literal(turn->request.target.data(), turn->request.target.size());
    if (!method_handle || !target_handle || !turn->exchange.claim(turn->token))
        return 0;
    turn->claimed = true;
    if (auto* metadata = turn->request.metadata; metadata && metadata->measure_timing) {
        timespec time{};
        if (clock_gettime(CLOCK_MONOTONIC, &time) || time.tv_sec < 0) return 0;
        const auto claimed = static_cast<std::uint64_t>(time.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(time.tv_nsec);
        metadata->move_to_claim_ns = claimed - metadata->mailbox_admitted_ns;
        metadata->timing_measured = true;
    }
    *method = method_handle;
    *target = target_handle;
    return 1;
}

extern "C" int oreslang_source_actor_frame_http_claim(
        std::int64_t ticket, std::int64_t* method, std::int64_t* target) noexcept {
    auto* turn = authenticated_turn();
    if (!turn || turn->unary) return 0;
    const char* ticket_bytes = nullptr;
    std::size_t ticket_size = 0;
    if (!ores_string_region_view(ticket, &ticket_bytes, &ticket_size) ||
            ticket_size != turn->ticket.size() ||
            std::string_view(ticket_bytes, ticket_size) != turn->ticket)
        return 0;

    return claim_request(turn, method, target);
}

extern "C" int oreslang_source_actor_frame_http_claim_unary(
        std::int64_t* method, std::int64_t* target) noexcept {
    auto* turn = authenticated_turn();
    return turn && turn->unary ? claim_request(turn, method, target) : 0;
}

extern "C" int oreslang_source_actor_frame_http_body_text(std::int64_t* out) noexcept {
    auto* turn = authenticated_turn();
    if (!turn || !turn->claimed || !out || turn->body_consumed || turn->response.status || turn->source.response_published || turn->resume_pc) return 0;
    turn->body_consumed = true;
    const auto body = turn->request.body;
    // Only the runtime may move a larger body. It never becomes a String.
    if (body.size() > 1024u * 1024) return 0;
    if (!ores_source_actor_string_valid_utf8(body.data(), body.size())) {
        turn->invalid_body_text = true;
        return 0;
    }
    // The reactor cannot reuse the request bytes before the DATA callback and
    // its String region retire. Only the region handle reaches the guest.
    const auto handle = ores_string_literal(body.empty() ? "" : body.data(), body.size());
    if (!handle) return 0;
    *out = handle;
    return 1;
}

extern "C" int oreslang_source_actor_frame_http_set_header(
        std::int64_t name, std::int64_t value) noexcept {
    auto* turn = authenticated_turn();
    if (!turn || turn->unary || !turn->claimed || turn->response.status || turn->source.response_published || turn->resume_pc) return 0;

    const char* name_bytes = nullptr;
    const char* value_bytes = nullptr;
    std::size_t name_size = 0;
    std::size_t value_size = 0;
    if (!ores_string_region_view(name, &name_bytes, &name_size) ||
            !ores_string_region_view(value, &value_bytes, &value_size) ||
            !name_size || name_size > 128 || value_size > 4096)
        return 0;
    std::string_view raw_name(name_bytes, name_size);
    std::string_view raw_value(value_bytes, value_size);
    if (!std::all_of(raw_name.begin(), raw_name.end(), header_name_byte) ||
            !valid_header_value(raw_value))
        return 0;

    try {
        std::string key(raw_name);
        for (auto& c : key) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (transport_header(key)) return 0;
        auto existing = std::find_if(turn->headers.begin(), turn->headers.end(),
            [&](const auto& field) { return field.first == key; });
        const bool replacing = existing != turn->headers.end();
        const std::size_t old_size = replacing ? existing->second.size() : 0;
        const std::size_t added_size = replacing ? value_size : name_size + value_size + 4;
        const std::size_t new_total = turn->header_bytes - old_size + added_size;
        if (new_total > 8192 || (!replacing && turn->headers.size() == 32)) return 0;
        std::string text(raw_value);
        if (replacing) existing->second = std::move(text);
        else turn->headers.emplace_back(std::move(key), std::move(text));
        turn->header_bytes = new_total;
        return 1;
    } catch (const std::bad_alloc&) {
        return 0;
    }
}

static int stage_response(HttpActorTurn* turn, std::int64_t status,
                          std::int64_t content_type, std::int64_t body) noexcept {
    if (!turn->claimed || !turn->accepts_response || turn->response.status || turn->source.response_published || turn->resume_pc ||
            status < 200 || status > 599)
        return 0;
    const char* type_data = nullptr;
    const char* body_data = nullptr;
    std::size_t type_size = 0;
    std::size_t body_size = 0;
    if (!ores_string_region_view(content_type, &type_data, &type_size) ||
            !ores_string_region_view(body, &body_data, &body_size) ||
            !type_size || type_size > 4096 || body_size > (turn->request.metadata ? 1024u * 1024 : static_cast<unsigned>(ORES_SOURCE_ACTOR_STRING_MAX_BYTES)))
        return 0;
    const std::string_view type(type_data, type_size);
    if (!valid_header_value(type)) return 0;
    try {
        turn->response = {static_cast<int>(status), std::string(type), std::string(body_data, body_size)};
        return 1;
    } catch (const std::bad_alloc&) {
        return 0;
    }
}

extern "C" int oreslang_source_actor_frame_http_respond(
        std::int64_t status, std::int64_t content_type, std::int64_t body) noexcept {
    auto* turn = authenticated_turn();
    return turn && !turn->unary ? stage_response(turn, status, content_type, body) : 0;
}

extern "C" int oreslang_source_actor_frame_http_return(
        std::int64_t status, std::int64_t content_type, std::int64_t body) noexcept {
    auto* turn = authenticated_turn();
    return turn && turn->unary ? stage_response(turn, status, content_type, body) : 0;
}

extern "C" int oreslang_source_actor_frame_http_end_after_response() noexcept {
    auto* turn = authenticated_turn();
    if (!turn || turn->unary || !turn->claimed || (!turn->response.status && !turn->source.response_published) || turn->response.end_actor_after_response)
        return 0;
    turn->response.end_actor_after_response = true;
    return 1;
}

extern "C" int oreslang_source_actor_frame_http_store_local(
        std::uint64_t index, std::int64_t value) noexcept {
    auto* turn = authenticated_turn();
    if (!turn || !turn->can_suspend || turn->resume_pc || index >= turn->locals.size()) return 0;
    turn->locals[index] = value;
    turn->initialized |= (1u << index);
    return 1;
}

extern "C" int oreslang_source_actor_frame_http_load_local(
        std::uint64_t index, std::int64_t* out) noexcept {
    auto* turn = authenticated_turn();
    if (!turn || !turn->resuming || !out || turn->resume_pc || index >= turn->locals.size()
            || !(turn->initialized & (1u << index))) return 0;
    *out = turn->locals[index];
    return 1;
}

extern "C" int oreslang_source_actor_frame_http_suspend_timer(
        std::uint64_t delay_ns, std::int64_t resume_pc) noexcept {
    auto* turn = authenticated_turn();
    if (!turn || !turn->can_suspend || !turn->claimed || turn->response.status || turn->source.response_published
            || turn->resume_pc || resume_pc <= 0 || resume_pc > INT32_MAX
            || delay_ns > 30000000000ull) return 0;
    turn->delay_ns = delay_ns;
    turn->resume_pc = resume_pc;
    return 1;
}

extern "C" int oreslang_source_actor_frame_http_suspend_cooperate(std::int64_t resume_pc) noexcept {
    auto* turn = authenticated_turn();
    if (!turn || !turn->can_suspend || !turn->claimed || turn->response.status || turn->source.response_published
            || turn->resume_pc || resume_pc <= 0 || resume_pc > INT32_MAX) return 0;
    turn->cooperate = true;
    turn->resume_pc = resume_pc;
    return 1;
}

// High-level source HTTP ABI. Every handle belongs to one authenticated
// receive invocation; generation tokens never alias a later invocation.
namespace {
using oreslang::runtime::NativeHttpFutureKind;
using oreslang::runtime::NativeHttpRequestMetadata;

std::atomic<std::uint64_t> next_actor_capability{1};
std::int64_t new_actor_capability() noexcept {
    auto value = next_actor_capability.load(std::memory_order_relaxed);
    do {
        if (!value || value >= (1ull << 61)) return 0;
    } while (!next_actor_capability.compare_exchange_weak(value, value + 1,
                 std::memory_order_relaxed));
    return static_cast<std::int64_t>(value | (1ull << 62));
}

HttpActorTurn* owned_exchange(std::int64_t exchange) noexcept {
    auto* turn = authenticated_turn();
    return turn && turn->claimed && exchange && turn->source.exchange == exchange
        ? turn : nullptr;
}

bool exchange_writable(const HttpActorTurn& turn) noexcept {
    return !turn.unary && !turn.response.status && !turn.source.response_published
        && !turn.source.streaming && !turn.resume_pc;
}

HttpActorTurn* owned_future(std::int64_t future) noexcept {
    auto* turn = authenticated_turn();
    return turn && future && turn->source.future == future ? turn : nullptr;
}

void clear_future(HttpActorTurn& turn) noexcept {
    turn.source.future = turn.source.future_string = 0;
    turn.source.future_kind = NativeHttpFutureKind::none;
    turn.source.future_awaited = false;
    turn.source.future_wire_ready = false;
    turn.source.chunk_start = turn.source.chunk_size = 0;
    if (turn.resources) {
        turn.resources->client_ready = false;
        turn.resources->client_error.reset();
        turn.resources->client_bytes.clear();
    }
}

int publish_string(std::string_view value, std::int64_t* out) noexcept {
    if (!out) return ORES_HTTP_DENIED;
    const auto handle = ores_string_literal(value.empty() ? "" : value.data(), value.size());
    if (!handle) return ORES_HTTP_DENIED;
    *out = handle;
    return ORES_HTTP_OK;
}

bool string_view_of(std::int64_t handle, std::string_view& out) noexcept {
    const char* bytes = nullptr;
    std::size_t size = 0;
    if (!ores_string_region_view(handle, &bytes, &size)) return false;
    out = std::string_view(bytes, size);
    return true;
}

bool ascii_case_equal(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    auto lower = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
    for (std::size_t i = 0; i < left.size(); ++i)
        if (lower(left[i]) != lower(right[i])) return false;
    return true;
}

int named_value(std::int64_t exchange, std::int64_t name, std::int64_t index,
                NativeHttpResponseHeaders NativeHttpRequestMetadata::*fields,
                bool ignore_case, std::int64_t* out) noexcept {
    auto* turn = owned_exchange(exchange);
    std::string_view key;
    if (!turn || index < 0 || !out || !string_view_of(name, key)) return ORES_HTTP_DENIED;
    if (const auto* metadata = turn->request.metadata)
        for (const auto& [field, value] : metadata->*fields)
            if (ignore_case ? ascii_case_equal(field, key) : field == key) {
                if (!index) return publish_string(value, out);
                --index;
            }
    return publish_string({}, out);
}

int metadata_string(std::int64_t exchange, std::string NativeHttpRequestMetadata::*member,
                    std::int64_t* out) noexcept {
    auto* turn = owned_exchange(exchange);
    if (!turn) return ORES_HTTP_DENIED;
    return publish_string(turn->request.metadata ? turn->request.metadata->*member : std::string_view{}, out);
}

template<class T>
int metadata_number(std::int64_t exchange, T NativeHttpRequestMetadata::*member,
                    std::int64_t* out) noexcept {
    auto* turn = owned_exchange(exchange);
    if (!turn || !out) return ORES_HTTP_DENIED;
    const T value = turn->request.metadata ? turn->request.metadata->*member : T{};
    if constexpr (std::is_unsigned_v<T>)
        if (value > static_cast<T>(INT64_MAX)) return ORES_HTTP_DENIED;
    *out = static_cast<std::int64_t>(value);
    return ORES_HTTP_OK;
}
}

extern "C" int32_t ores_source_http_actor_impl_claim(int64_t ticket, int64_t* exchange_out) {
    auto* turn = authenticated_turn();
    if (!turn || !exchange_out || turn->source.exchange) return ORES_HTTP_DENIED;
    const auto token = new_actor_capability();
    std::int64_t method = 0, target = 0;
    if (!token || !oreslang_source_actor_frame_http_claim(ticket, &method, &target))
        return ORES_HTTP_DENIED;
    *exchange_out = turn->source.exchange = token;
    return ORES_HTTP_OK;
}

extern "C" int32_t ores_source_http_actor_impl_request(int64_t* request_out) {
    auto* turn = authenticated_turn();
    if (!turn || !request_out || turn->source.exchange) return ORES_HTTP_DENIED;
    const auto token = new_actor_capability();
    std::int64_t method = 0, target = 0;
    if (!token || !oreslang_source_actor_frame_http_claim_unary(&method, &target))
        return ORES_HTTP_DENIED;
    *request_out = turn->source.exchange = token;
    return ORES_HTTP_OK;
}

extern "C" int32_t ores_source_http_actor_impl_unary_response(int64_t status, int64_t content_type,
                                                              int64_t body, int64_t* response_out) {
    auto* turn = authenticated_turn();
    if (!turn || !turn->unary || !response_out || turn->unary_response_handle) return ORES_HTTP_DENIED;
    const auto token = new_actor_capability();
    if (!token || !stage_response(turn, status, content_type, body)) return ORES_HTTP_DENIED;
    turn->unary_response = std::move(turn->response);
    turn->response = {};
    *response_out = turn->unary_response_handle = token;
    return ORES_HTTP_OK;
}

extern "C" int32_t ores_source_http_actor_impl_unary_return(int64_t response) {
    auto* turn = authenticated_turn();
    if (!turn || !turn->unary || !turn->claimed || !response || turn->unary_response_handle != response
            || turn->response.status) return ORES_HTTP_DENIED;
    turn->response = std::move(turn->unary_response);
    turn->unary_response_handle = 0;
    return ORES_HTTP_OK;
}

extern "C" int32_t ores_source_http_actor_impl_end(void) {
    return oreslang_source_actor_frame_http_end_after_response() ? ORES_HTTP_OK : ORES_HTTP_DENIED;
}

extern "C" int32_t ores_source_http_actor_impl_exchange_method(int64_t exchange, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    return turn ? publish_string(turn->request.method, out) : ORES_HTTP_DENIED;
}

extern "C" int32_t ores_source_http_actor_impl_exchange_target(int64_t exchange, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    return turn ? publish_string(turn->request.target, out) : ORES_HTTP_DENIED;
}

#define SOURCE_METADATA_STRING(name) \
extern "C" int32_t ores_source_http_actor_impl_exchange_##name(int64_t exchange, int64_t* out) { \
    return metadata_string(exchange, &NativeHttpRequestMetadata::name, out); \
}
SOURCE_METADATA_STRING(operation_id)
SOURCE_METADATA_STRING(request_id)
#undef SOURCE_METADATA_STRING
// Most programs never read this, so the text is only made when one does.
extern "C" int32_t ores_source_http_actor_impl_exchange_server_timing(int64_t exchange, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    if (!turn) return ORES_HTTP_DENIED;
    const auto* metadata = turn->request.metadata;
    if (!metadata || !metadata->timing_measured) return publish_string({}, out);
    const auto startup = metadata->mailbox_admitted_ns + metadata->move_to_claim_ns - metadata->accept_ready_ns;
    char timing[128];
    const auto count = std::snprintf(timing, sizeof timing, "actor-startup;dur=%.4f, move-to-claim;dur=%.4f",
        static_cast<double>(startup) / 1000000.0, static_cast<double>(metadata->move_to_claim_ns) / 1000000.0);
    if (count < 0 || static_cast<std::size_t>(count) >= sizeof timing) return ORES_HTTP_DENIED;
    return publish_string(std::string_view{timing, static_cast<std::size_t>(count)}, out);
}

#define SOURCE_METADATA_NUMBER(name) \
extern "C" int32_t ores_source_http_actor_impl_exchange_##name(int64_t exchange, int64_t* out) { \
    return metadata_number(exchange, &NativeHttpRequestMetadata::name, out); \
}
SOURCE_METADATA_NUMBER(pipeline_id)
SOURCE_METADATA_NUMBER(contract_id)
SOURCE_METADATA_NUMBER(admitted_ns)
SOURCE_METADATA_NUMBER(move_to_claim_ns)
SOURCE_METADATA_NUMBER(http_queued_ns)
SOURCE_METADATA_NUMBER(accept_ready_ns)
#undef SOURCE_METADATA_NUMBER

extern "C" int32_t ores_source_http_actor_impl_exchange_path_size(int64_t exchange, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    if (!turn || !out) return ORES_HTTP_DENIED;
    *out = turn->request.metadata ? static_cast<int64_t>(turn->request.metadata->path.size()) : 0;
    return ORES_HTTP_OK;
}

extern "C" int32_t ores_source_http_actor_impl_exchange_path_at(int64_t exchange, int64_t index, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    if (!turn || !turn->request.metadata || index < 0
            || static_cast<uint64_t>(index) >= turn->request.metadata->path.size()) return ORES_HTTP_DENIED;
    return publish_string(turn->request.metadata->path[static_cast<std::size_t>(index)], out);
}

extern "C" int32_t ores_source_http_actor_impl_exchange_can_respond(int64_t exchange, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    if (!turn || !out) return ORES_HTTP_DENIED;
    *out = exchange_writable(*turn) ? 1 : 0;
    return ORES_HTTP_OK;
}

extern "C" int32_t ores_source_http_actor_impl_exchange_param(int64_t exchange, int64_t name, int64_t* out) {
    return named_value(exchange, name, 0, &NativeHttpRequestMetadata::params, false, out);
}
extern "C" int32_t ores_source_http_actor_impl_exchange_param_at(int64_t exchange, int64_t name,
                                                                  int64_t index, int64_t* out) {
    return named_value(exchange, name, index, &NativeHttpRequestMetadata::params, false, out);
}
extern "C" int32_t ores_source_http_actor_impl_exchange_param_size(int64_t exchange, int64_t name, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    std::string_view key;
    if (!turn || !out || !string_view_of(name, key)) return ORES_HTTP_DENIED;
    std::int64_t count = 0;
    if (const auto* metadata = turn->request.metadata)
        for (const auto& field : metadata->params) if (field.first == key) ++count;
    *out = count;
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_actor_impl_exchange_query(int64_t exchange, int64_t name, int64_t* out) {
    return named_value(exchange, name, 0, &NativeHttpRequestMetadata::query, false, out);
}
extern "C" int32_t ores_source_http_actor_impl_exchange_header(int64_t exchange, int64_t name, int64_t* out) {
    return named_value(exchange, name, 0, &NativeHttpRequestMetadata::headers, true, out);
}
extern "C" int32_t ores_source_http_actor_impl_exchange_cookie(int64_t exchange, int64_t name, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    std::string_view key;
    if (!turn || !out || !string_view_of(name, key)) return ORES_HTTP_DENIED;
    if (const auto* metadata = turn->request.metadata)
        for (const auto& [field, value] : metadata->headers) {
            if (!ascii_case_equal(field, "cookie")) continue;
            std::string_view remaining(value);
            while (!remaining.empty()) {
                const auto separator = remaining.find(';');
                auto pair = remaining.substr(0, separator);
                while (!pair.empty() && (pair.front() == ' ' || pair.front() == '\t')) pair.remove_prefix(1);
                const auto equals = pair.find('=');
                if (equals != std::string_view::npos && pair.substr(0, equals) == key)
                    return publish_string(pair.substr(equals + 1), out);
                if (separator == std::string_view::npos) break;
                remaining.remove_prefix(separator + 1);
            }
        }
    return publish_string({}, out);
}

extern "C" int32_t ores_source_http_actor_impl_exchange_set_header(int64_t exchange, int64_t name, int64_t value) {
    auto* turn = owned_exchange(exchange);
    if (!turn || !exchange_writable(*turn)) return ORES_HTTP_DENIED;
    return oreslang_source_actor_frame_http_set_header(name, value) ? ORES_HTTP_OK : ORES_HTTP_THROW;
}

extern "C" int32_t ores_source_http_actor_impl_exchange_respond(int64_t exchange, int64_t status,
                                                               int64_t content_type, int64_t body, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    if (!turn || !out || !exchange_writable(*turn) || turn->source.future) return ORES_HTTP_DENIED;
    const auto token = new_actor_capability();
    if (!token || !stage_response(turn, status, content_type, body)) return ORES_HTTP_DENIED;
    turn->source.future_kind = NativeHttpFutureKind::response;
    *out = turn->source.future = token;
    return ORES_HTTP_OK;
}

extern "C" int32_t ores_source_http_actor_impl_exchange_body_text(int64_t exchange, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    if (!turn || !out || turn->source.future) return ORES_HTTP_DENIED;
    const auto token = new_actor_capability();
    if (!token || !oreslang_source_actor_frame_http_body_text(&turn->source.future_string))
        return turn->invalid_body_text ? ORES_HTTP_THROW : ORES_HTTP_DENIED;
    turn->source.future_kind = NativeHttpFutureKind::body_text;
    *out = turn->source.future = token;
    return ORES_HTTP_OK;
}

extern "C" int32_t ores_source_http_actor_impl_future_await(int64_t future, int64_t resume_pc) {
    auto* turn = owned_future(future);
    if (!turn || turn->source.future_awaited || resume_pc <= 0 || resume_pc > INT32_MAX
            || turn->resume_pc) return ORES_HTTP_AWAIT_DENIED;
    if (turn->source.future_kind == NativeHttpFutureKind::client_request ||
            turn->source.future_kind == NativeHttpFutureKind::client_read ||
            turn->source.future_kind == NativeHttpFutureKind::client_transfer ||
            turn->source.future_kind == NativeHttpFutureKind::client_close) {
        if (!turn->resources || !turn->can_suspend) return ORES_HTTP_AWAIT_DENIED;
        turn->source.future_awaited = true;
        // The transport hands the socket over when this receive first parks.
        if (turn->source.future_kind == NativeHttpFutureKind::client_transfer && !turn->resuming
                && !turn->resources->client_ready) {
            turn->resume_pc = resume_pc;
            return ORES_HTTP_AWAIT_PARKED;
        }
        const auto result = turn->resources->advance(turn->source.future_kind);
        if (turn->source.future_kind == NativeHttpFutureKind::client_transfer && turn->request.metadata
                && turn->request.metadata->downstream.finished) turn->source.response_published = true;
        if (result == oreslang::runtime::http_client::Progress::parked) {
            turn->resume_pc = resume_pc;
            return ORES_HTTP_AWAIT_PARKED;
        }
        return result == oreslang::runtime::http_client::Progress::ready ? ORES_HTTP_AWAIT_READY : ORES_HTTP_AWAIT_THROW;
    }
    if (turn->source.future_kind == NativeHttpFutureKind::body_text || turn->source.future_kind == NativeHttpFutureKind::body_bytes) {
        turn->source.future_awaited = true;
        return ORES_HTTP_AWAIT_READY;
    }
    if ((turn->source.future_kind != NativeHttpFutureKind::response && turn->source.future_kind != NativeHttpFutureKind::stream) || !turn->can_suspend
            || !turn->response.status) return ORES_HTTP_AWAIT_DENIED;
    turn->source.future_awaited = true;
    turn->awaiting_response = true;
    turn->resume_pc = resume_pc;
    return ORES_HTTP_AWAIT_PARKED;
}

extern "C" int32_t ores_source_http_actor_impl_future_take_string(int64_t future, int64_t* out) {
    auto* turn = owned_future(future);
    if (!turn || !out || !turn->source.future_awaited
            || turn->source.future_kind != NativeHttpFutureKind::body_text) return ORES_HTTP_DENIED;
    *out = turn->source.future_string;
    clear_future(*turn);
    return ORES_HTTP_OK;
}

extern "C" int32_t ores_source_http_actor_impl_future_take_void(int64_t future) {
    auto* turn = owned_future(future);
    if (turn && turn->source.future_awaited && (turn->source.future_kind == NativeHttpFutureKind::client_close
                || turn->source.future_kind == NativeHttpFutureKind::client_transfer) &&
            turn->resources && turn->resources->client_ready && !turn->resources->client_error) {
        clear_future(*turn); return ORES_HTTP_OK;
    }
    if (!turn || !turn->source.future_awaited || !turn->source.future_wire_ready
            || (turn->source.future_kind != NativeHttpFutureKind::response && turn->source.future_kind != NativeHttpFutureKind::stream)) return ORES_HTTP_DENIED;
    clear_future(*turn);
    return ORES_HTTP_OK;
}

extern "C" int32_t ores_source_http_actor_impl_future_discard(int64_t future) {
    auto* turn = owned_future(future);
    if (!turn || turn->source.future_awaited) return ORES_HTTP_DENIED;
    if (turn->source.future_kind == NativeHttpFutureKind::stream) return ORES_HTTP_DENIED;
    if (turn->source.future_kind == NativeHttpFutureKind::response) {
        // Response authority has already been consumed; the transport output
        // remains staged, but no retained completion is registered.
        if (!turn->response.status) return ORES_HTTP_DENIED;
    }
    clear_future(*turn);
    return ORES_HTTP_OK;
}

namespace {
bool stream_writable(const HttpActorTurn& turn) noexcept {
    return !turn.unary && turn.source.streaming && !turn.source.response_published
        && !turn.response.status && !turn.source.future && !turn.resume_pc;
}
int stage_stream(HttpActorTurn& turn, NativeHttpWireAction action, std::string_view data,
                 std::int64_t* out) {
    if (!out) return ORES_HTTP_DENIED;
    const auto token = new_actor_capability();
    if (!token) return ORES_HTTP_DENIED;
    try {
        turn.response.status = 200; // Presence of an outbound wire segment.
        turn.response.action = action;
        turn.response.body = data;
        turn.source.future_kind = NativeHttpFutureKind::stream;
        *out = turn.source.future = token;
        return ORES_HTTP_OK;
    } catch (const std::bad_alloc&) {
        turn.response = {};
        return ORES_HTTP_THROW;
    }
}
}
extern "C" int32_t ores_source_http_actor_impl_exchange_start(int64_t exchange, int64_t status,
        int64_t content_type, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    std::string_view type;
    if (!turn || !out || !exchange_writable(*turn) || turn->source.future
            || !string_view_of(content_type, type)) return ORES_HTTP_DENIED;
    if (status < 200 || status > 599 || status == 204 || status == 205 || status == 304
            || type.empty() || type.size() > 4096 || !valid_header_value(type)) return ORES_HTTP_THROW;
    const auto token = new_actor_capability();
    if (!token) return ORES_HTTP_DENIED;
    try {
        turn->response = {static_cast<int>(status), std::string(type), {}, false, NativeHttpWireAction::stream_start};
        turn->source.future_kind = NativeHttpFutureKind::stream;
        *out = turn->source.future = token;
        return ORES_HTTP_OK;
    } catch (const std::bad_alloc&) { return ORES_HTTP_THROW; }
}
extern "C" int32_t ores_source_http_actor_impl_exchange_read_chunk(int64_t exchange, int64_t limit, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    if (!turn || !out || turn->body_consumed || turn->source.future || turn->source.response_published) return ORES_HTTP_DENIED;
    if (limit <= 0 || limit > 1024 * 1024) return ORES_HTTP_THROW;
    const auto token = new_actor_capability();
    if (!token) return ORES_HTTP_DENIED;
    turn->source.chunk_start = turn->source.body_cursor;
    turn->source.chunk_size = std::min(turn->request.body.size() - turn->source.body_cursor, static_cast<std::size_t>(limit));
    turn->source.body_cursor += turn->source.chunk_size;
    turn->source.future_kind = NativeHttpFutureKind::body_bytes;
    *out = turn->source.future = token;
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_actor_impl_exchange_write_bytes(int64_t exchange, const uint8_t* data, uint64_t size, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    if (!turn || !out || !stream_writable(*turn) || (!data && size)) return ORES_HTTP_DENIED;
    if (size > 1024 * 1024) return ORES_HTTP_THROW;
    return stage_stream(*turn, NativeHttpWireAction::stream_chunk,
        std::string_view(data ? reinterpret_cast<const char*>(data) : "", static_cast<std::size_t>(size)), out);
}
extern "C" int32_t ores_source_http_actor_impl_exchange_write_text(int64_t exchange, int64_t value, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    std::string_view text;
    if (!turn || !stream_writable(*turn) || !string_view_of(value, text)) return ORES_HTTP_DENIED;
    if (text.size() > 1024 * 1024) return ORES_HTTP_THROW;
    return stage_stream(*turn, NativeHttpWireAction::stream_chunk, text, out);
}
extern "C" int32_t ores_source_http_actor_impl_exchange_finish(int64_t exchange, int64_t* out) {
    auto* turn = owned_exchange(exchange);
    if (!turn || !stream_writable(*turn)) return ORES_HTTP_DENIED;
    return stage_stream(*turn, NativeHttpWireAction::stream_finish, {}, out);
}
extern "C" int32_t ores_source_http_actor_impl_exchange_abort(int64_t exchange) {
    auto* turn = owned_exchange(exchange);
    if (!turn || turn->unary || turn->source.response_published || turn->response.status || turn->source.future) return ORES_HTTP_DENIED;
    turn->response.status = 500;
    turn->response.action = NativeHttpWireAction::abort;
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_actor_impl_future_byte_count(int64_t future, uint64_t* out) {
    auto* turn = owned_future(future);
    if (turn && out && turn->source.future_awaited && turn->source.future_kind == NativeHttpFutureKind::client_read &&
            turn->resources && turn->resources->client_ready && !turn->resources->client_error) {
        *out = turn->resources->client_bytes.size(); return ORES_HTTP_OK;
    }
    if (!turn || !out || !turn->source.future_awaited || turn->source.future_kind != NativeHttpFutureKind::body_bytes) return ORES_HTTP_DENIED;
    *out = turn->source.chunk_size;
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_actor_impl_future_take_bytes(int64_t future, uint8_t* destination,
        uint64_t capacity, uint64_t* out) {
    auto* turn = owned_future(future);
    if (turn && out && turn->source.future_awaited && turn->source.future_kind == NativeHttpFutureKind::client_read &&
            turn->resources && turn->resources->client_ready && !turn->resources->client_error) {
        const auto count = turn->resources->client_bytes.size();
        if (capacity < count || (!destination && count)) return ORES_HTTP_DENIED;
        if (count) std::memcpy(destination, turn->resources->client_bytes.data(), count);
        *out = count; clear_future(*turn); return ORES_HTTP_OK;
    }
    if (!turn || !out || !turn->source.future_awaited || turn->source.future_kind != NativeHttpFutureKind::body_bytes
            || capacity < turn->source.chunk_size || (!destination && turn->source.chunk_size)) return ORES_HTTP_DENIED;
    const auto count = turn->source.chunk_size;
    if (count) std::memcpy(destination, turn->request.body.data() + turn->source.chunk_start, count);
    *out = count;
    clear_future(*turn);
    return ORES_HTTP_OK;
}

namespace {
int source_actor_output(int64_t value, int64_t resume_pc, int channel) {
    auto* turn = authenticated_turn();
    std::string_view text;
    if (!turn || !turn->can_suspend || !turn->claimed || turn->resume_pc || turn->response.status
            || turn->source.future || turn->source.output_ready || resume_pc <= 0 || resume_pc > INT32_MAX
            || !string_view_of(value, text)) return ORES_HTTP_AWAIT_DENIED;
    if (text.size() > 65536) return ORES_HTTP_AWAIT_THROW;
    try {
        turn->output_text = text;
        turn->output_text += '\n';
        turn->output_channel = channel;
        turn->resume_pc = resume_pc;
        return ORES_HTTP_AWAIT_PARKED;
    } catch (const std::bad_alloc&) { return ORES_HTTP_AWAIT_THROW; }
}
}
extern "C" int32_t ores_source_http_actor_println(int64_t value, int64_t resume_pc) {
    return source_actor_output(value, resume_pc, 1);
}
extern "C" int32_t ores_source_http_actor_log(int64_t value, int64_t resume_pc) {
    return source_actor_output(value, resume_pc, 2);
}
extern "C" int32_t ores_source_http_actor_println_result(void) {
    auto *turn = authenticated_turn();
    if (!turn || !turn->source.output_ready)
        return ORES_HTTP_DENIED;
    turn->source.output_ready = false;
    return ORES_HTTP_OK;
}
namespace {
using oreslang::runtime::NativeHttpFutureKind;
using oreslang::runtime::NativeHttpInvocationResources;
namespace client = oreslang::runtime::http_client;
NativeHttpInvocationResources *invocation_resources(HttpActorTurn *turn) {
    if (!turn || !turn->claimed || !turn->can_suspend)
        return nullptr;
    if (!turn->resources)
        turn->resources.reset(new (std::nothrow) NativeHttpInvocationResources);
    return turn->resources.get();
}
int client_error_receipt(const client::Error &error, int64_t *code, int64_t *message) {
    if (!code || !message)
        return ORES_HTTP_DENIED;
    const auto text = ores_string_region_owned_copy(error.message.data(), error.message.size());
    if (!text)
        return ORES_HTTP_DENIED;
    *code = static_cast<int64_t>(error.kind);
    *message = text;
    return ORES_HTTP_OK;
}
int client_future(HttpActorTurn &turn, NativeHttpFutureKind kind, int64_t *out) {
    if (!out || turn.source.future || turn.resume_pc)
        return ORES_HTTP_DENIED;
    const auto token = new_actor_capability();
    if (!token)
        return ORES_HTTP_DENIED;
    turn.source.future_kind = kind;
    *out = turn.source.future = token;
    return ORES_HTTP_OK;
}
NativeHttpInvocationResources *owned_client_response(HttpActorTurn *turn, int64_t handle, bool closed_ok = false) {
    auto *resources = turn ? turn->resources.get() : nullptr;
    return resources && handle && resources->response_handle == handle && (closed_ok || !resources->response_closed)
               ? resources
               : nullptr;
}
NativeHttpInvocationResources *owned_client_body(HttpActorTurn *turn, int64_t handle, bool closed_ok = false) {
    auto *resources = turn ? turn->resources.get() : nullptr;
    return resources && handle && resources->body_handle == handle && (closed_ok || !resources->body_closed) ? resources
                                                                                                             : nullptr;
}
} // namespace
extern "C" int32_t ores_source_http_actor_invocation_storage(uint64_t bytes, uint64_t alignment,
                                                             OresSourceHttpInvocationRetireV1 retire, void **out) {
    return ores_source_http_actor_invocation_storage_v2(bytes, bytes, alignment, retire, out);
}
extern "C" int32_t ores_source_http_actor_invocation_storage_v2(uint64_t bytes, uint64_t cleared, uint64_t alignment,
                                                                OresSourceHttpInvocationRetireV1 retire, void **out) {
    auto *turn = authenticated_turn();
    // Persistent frame allocation precedes the initial mail claim.
    if (!turn || !turn->can_suspend || !out || !retire || !bytes || bytes > 64u * 1024 * 1024 || cleared > bytes ||
        alignment < sizeof(void *) || alignment > 4096 || (alignment & (alignment - 1)))
        return ORES_HTTP_DENIED;
    if (!turn->resources)
        turn->resources.reset(new (std::nothrow) NativeHttpInvocationResources);
    if (!turn->resources)
        return ORES_HTTP_DENIED;
    auto &r = *turn->resources;
    if (!r.storage) {
        if (turn->resuming || posix_memalign(&r.storage, alignment, bytes))
            return ORES_HTTP_DENIED;
        std::memset(r.storage, 0, cleared);
        r.storage_size = bytes;
        r.storage_alignment = alignment;
        r.retire_storage = retire;
        if (!ores_record_region_root_create(&r.records) || !r.attach_records())
            return ORES_HTTP_DENIED;
    }
    if (r.storage_size != bytes || r.storage_alignment != alignment || r.retire_storage != retire ||
        !r.records_attached)
        return ORES_HTTP_DENIED;
    *out = r.storage;
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_actor_byte_buffer(uint64_t count, uint8_t **out) {
    auto *r = invocation_resources(authenticated_turn());
    if (!r || !out || count > 1024 * 1024)
        return ORES_HTTP_DENIED;
    try {
        r->byte_staging.resize(std::max<uint64_t>(1, count));
    } catch (const std::bad_alloc &) {
        return ORES_HTTP_DENIED;
    }
    *out = r->byte_staging.data();
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_client_request(int64_t method, int64_t url,
                                                   const OresSourceHttpHeaderPairV1 *headers, uint64_t count,
                                                   int64_t *out) {
    auto *turn = authenticated_turn();
    auto *r = invocation_resources(turn);
    std::string_view m, u;
    if (!r || !out || turn->source.future || (!headers && count) || count > 128 || !string_view_of(method, m) ||
        !string_view_of(url, u))
        return ORES_HTTP_DENIED;
    try {
        client::Headers fields;
        for (uint64_t i = 0; i < count; ++i) {
            std::string_view n, v;
            if (!string_view_of(headers[i].name, n) || !string_view_of(headers[i].value, v))
                return ORES_HTTP_DENIED;
            fields.emplace_back(n, v);
        }
        r->client_ready = false;
        r->client_error.reset();
        r->client_bytes.clear();
        if (r->client && !r->response_closed) {
            r->client_error = client::Error{client::ErrorKind::resource, "HTTP invocation already owns a response"};
            r->client_ready = true;
        } else {
            r->client.reset();
            r->response_handle = r->body_handle = 0;
            r->response_closed = r->body_closed = false;
            auto *pool = turn->request.metadata ? turn->request.metadata->client_pool : nullptr;
            if (!pool) {
                r->client_error = client::Error{client::ErrorKind::permission, "HTTP client authority unavailable"};
                r->client_ready = true;
            } else {
                r->client = std::make_unique<client::Exchange>(*pool);
                if (!r->client->start(m, u, fields)) {
                    r->client_error = r->client->error();
                    r->client_ready = true;
                }
            }
        }
        return client_future(*turn, NativeHttpFutureKind::client_request, out);
    } catch (const std::bad_alloc &) {
        return ORES_HTTP_DENIED;
    }
}
namespace {
// A forward or transfer that failed before it started throws from its await.
int client_failure(HttpActorTurn &turn, NativeHttpInvocationResources &r, NativeHttpFutureKind kind, client::Error error,
                   int64_t *out) {
    r.client_error = std::move(error);
    r.client_ready = true;
    return client_future(turn, kind, out);
}
client::Downstream *transfer_target(HttpActorTurn *turn, const int64_t *out) {
    if (!turn || !out || !exchange_writable(*turn) || turn->source.future || !turn->accepts_response ||
        !turn->request.metadata || turn->request.metadata->downstream.fd < 0)
        return nullptr;
    auto *r = invocation_resources(turn);
    if (!r || r->transfer)
        return nullptr;
    r->client_ready = false;
    r->client_error.reset();
    return &turn->request.metadata->downstream;
}
std::string response_head(const HttpActorTurn &turn, int status, bool close) {
    std::string head;
    head.reserve(512 + turn.header_bytes);
    head += "HTTP/1.1 " + std::to_string(status) + " Response\r\nConnection: ";
    head += close ? "close\r\n" : "keep-alive\r\n";
    return head;
}
void append_fields(std::string &head, const NativeHttpResponseHeaders &fields, std::string_view except = {}) {
    for (const auto &[name, value] : fields)
        if (name != except)
            head.append(name).append(": ").append(value).append("\r\n");
}
} // namespace
extern "C" int32_t ores_source_http_client_forward(int64_t exchange, int64_t method, int64_t url,
                                                   const OresSourceHttpHeaderPairV1 *headers, uint64_t count,
                                                   int64_t max_body, int64_t *out) {
    using client::ErrorKind;
    constexpr auto kind = NativeHttpFutureKind::client_request;
    auto *turn = owned_exchange(exchange);
    auto *r = invocation_resources(turn);
    std::string_view m, u;
    if (!r || !out || turn->source.future || turn->source.response_published || (!headers && count) || count > 128 ||
        !turn->request.metadata || !string_view_of(method, m) || !string_view_of(url, u))
        return ORES_HTTP_DENIED;
    try {
        client::Headers changes;
        for (uint64_t i = 0; i < count; ++i) {
            std::string_view n, v;
            if (!string_view_of(headers[i].name, n) || !string_view_of(headers[i].value, v))
                return ORES_HTTP_DENIED;
            changes.emplace_back(n, v);
        }
        r->client_ready = false;
        r->client_error.reset();
        r->client_bytes.clear();
        if (r->client && !r->response_closed)
            return client_failure(*turn, *r, kind, {ErrorKind::resource, "HTTP invocation already owns a response"}, out);
        r->transfer.reset();
        r->client.reset();
        r->response_handle = r->body_handle = 0;
        r->response_closed = r->body_closed = false;
        const auto &metadata = *turn->request.metadata;
        if (!metadata.client_pool)
            return client_failure(*turn, *r, kind, {ErrorKind::permission, "HTTP client authority unavailable"}, out);
        client::Upload upload;
        for (const auto &[name, value] : metadata.headers) {
            (void)value;
            if (name == "content-length") upload.framing = client::Upload::Framing::length;
            else if (name == "transfer-encoding") upload.framing = client::Upload::Framing::chunked;
        }
        upload.body = turn->request.body;
        if (max_body < 0 || upload.body.size() > static_cast<uint64_t>(max_body))
            return client_failure(*turn, *r, kind, {ErrorKind::resource, "HTTP request body exceeds the forward limit"}, out);
        if (upload.framing != client::Upload::Framing::none) {
            if (turn->body_consumed || turn->source.body_cursor)
                return client_failure(*turn, *r, kind, {ErrorKind::consumed, "HTTP request body already consumed"}, out);
            turn->body_consumed = true;
        }
        r->client = std::make_unique<client::Exchange>(*metadata.client_pool);
        if (!r->client->forward(m, u, metadata.headers, changes, upload))
            return client_failure(*turn, *r, kind, r->client->error(), out);
        return client_future(*turn, kind, out);
    } catch (const std::bad_alloc &) {
        return ORES_HTTP_DENIED;
    }
}
extern "C" int32_t ores_source_http_exchange_relay(int64_t exchange, int64_t status, int64_t content_type, int64_t body,
                                                   int64_t max_bytes, int64_t *out) {
    using client::ErrorKind;
    constexpr auto kind = NativeHttpFutureKind::client_transfer;
    auto *turn = owned_exchange(exchange);
    auto *target = transfer_target(turn, out);
    auto *r = owned_client_body(turn, body, true);
    std::string_view type;
    if (!target || !r || !r->client || !string_view_of(content_type, type))
        return ORES_HTTP_DENIED;
    try {
        const bool consumed = r->body_closed || r->response_closed;
        r->body_closed = r->response_closed = true;
        if (consumed)
            return client_failure(*turn, *r, kind, {ErrorKind::consumed, "HTTP body closed"}, out);
        if (status < 200 || status > 599 || type.empty() || type.size() > 4096 || !valid_header_value(type) ||
            max_bytes < 0 || static_cast<uint64_t>(max_bytes) > client::max_relay_body) {
            (void)r->client->close();
            return client_failure(*turn, *r, kind, {ErrorKind::resource, "invalid HTTP relay status, media or limit"}, out);
        }
        auto head = response_head(*turn, static_cast<int>(status), target->close);
        head.append("Content-Type: ").append(type).append("\r\n");
        append_fields(head, turn->headers, "content-type");
        r->transfer = std::make_unique<client::Relay>(*target, *r->client, static_cast<int>(status), std::move(head),
                                                      static_cast<uint64_t>(max_bytes));
        return client_future(*turn, kind, out);
    } catch (const std::bad_alloc &) {
        return ORES_HTTP_DENIED;
    }
}
extern "C" int32_t ores_source_http_exchange_relay_response(int64_t exchange, int64_t response, int64_t max_bytes,
                                                            int64_t *out) {
    using client::ErrorKind;
    constexpr auto kind = NativeHttpFutureKind::client_transfer;
    auto *turn = owned_exchange(exchange);
    auto *target = transfer_target(turn, out);
    auto *r = owned_client_response(turn, response, true);
    if (!target || !r || !r->client)
        return ORES_HTTP_DENIED;
    try {
        const bool consumed = r->response_closed || r->body_closed || r->body_handle;
        r->body_closed = r->response_closed = true;
        if (consumed || max_bytes < 0 || static_cast<uint64_t>(max_bytes) > client::max_relay_body) {
            (void)r->client->close();
            return client_failure(*turn, *r, kind,
                                  consumed ? client::Error{ErrorKind::consumed, "HTTP response body already consumed"}
                                           : client::Error{ErrorKind::resource, "invalid HTTP relay limit"},
                                  out);
        }
        const int status = r->client->status();
        auto head = response_head(*turn, status, target->close);
        client::append_end_to_end(head, r->client->headers(), turn->headers);
        append_fields(head, turn->headers);
        r->transfer = std::make_unique<client::Relay>(*target, *r->client, status, std::move(head),
                                                      static_cast<uint64_t>(max_bytes));
        return client_future(*turn, kind, out);
    } catch (const std::bad_alloc &) {
        return ORES_HTTP_DENIED;
    }
}
extern "C" int32_t ores_source_http_exchange_tunnel(int64_t exchange, int64_t authority, int64_t idle_ms, int64_t *out) {
    using client::ErrorKind;
    constexpr auto kind = NativeHttpFutureKind::client_transfer;
    auto *turn = owned_exchange(exchange);
    auto *target = transfer_target(turn, out);
    std::string_view text;
    if (!target || !string_view_of(authority, text))
        return ORES_HTTP_DENIED;
    try {
        auto &r = *turn->resources;
        if (!target->connect)
            return client_failure(*turn, r, kind, {ErrorKind::transport, "HTTP tunnel requires a CONNECT request"}, out);
        if (idle_ms <= 0 || idle_ms > 86400000)
            return client_failure(*turn, r, kind, {ErrorKind::resource, "invalid HTTP tunnel idle time"}, out);
        auto endpoint = client::numeric_endpoint(text);
        auto *pool = turn->request.metadata->client_pool;
        if (!endpoint || !pool || !pool->authorized(*endpoint))
            return client_failure(*turn, r, kind, {ErrorKind::permission, "HTTP connect origin denied"}, out);
        r.transfer = std::make_unique<client::Tunnel>(*target, *pool, std::move(*endpoint), static_cast<uint64_t>(idle_ms));
        return client_future(*turn, kind, out);
    } catch (const std::bad_alloc &) {
        return ORES_HTTP_DENIED;
    }
}
extern "C" int32_t ores_source_http_future_result_status(int64_t future) {
    auto *turn = owned_future(future);
    if (!turn || !turn->source.future_awaited)
        return ORES_HTTP_AWAIT_DENIED;
    switch (turn->source.future_kind) {
    case NativeHttpFutureKind::client_request:
    case NativeHttpFutureKind::client_read:
    case NativeHttpFutureKind::client_close:
    case NativeHttpFutureKind::client_transfer:
        if (!turn->resources || !turn->resources->client_ready)
            return ORES_HTTP_AWAIT_DENIED;
        return turn->resources->client_error ? ORES_HTTP_AWAIT_THROW : ORES_HTTP_AWAIT_READY;
    case NativeHttpFutureKind::body_text:
    case NativeHttpFutureKind::body_bytes:
        return ORES_HTTP_AWAIT_READY;
    case NativeHttpFutureKind::response:
    case NativeHttpFutureKind::stream:
        return turn->source.future_wire_ready ? ORES_HTTP_AWAIT_READY : ORES_HTTP_AWAIT_DENIED;
    default:
        return ORES_HTTP_AWAIT_DENIED;
    }
}
extern "C" int32_t ores_source_http_future_take_error(int64_t future, int64_t *code, int64_t *message) {
    auto *turn = owned_future(future);
    if (!turn || !turn->resources || !turn->source.future_awaited || !turn->resources->client_ready ||
        !turn->resources->client_error)
        return ORES_HTTP_DENIED;
    const int status = client_error_receipt(*turn->resources->client_error, code, message);
    if (status == ORES_HTTP_OK) {
        if (turn->source.future_kind == NativeHttpFutureKind::client_request && !turn->resources->response_handle) {
            turn->resources->client.reset();
            turn->resources->response_closed = true;
        }
        clear_future(*turn);
    }
    return status;
}
extern "C" int32_t ores_source_http_future_take_client_response(int64_t future, int64_t *out) {
    auto *turn = owned_future(future);
    if (!turn || !out || turn->source.future_kind != NativeHttpFutureKind::client_request ||
        ores_source_http_future_result_status(future) != ORES_HTTP_AWAIT_READY)
        return ORES_HTTP_DENIED;
    auto &r = *turn->resources;
    const auto token = new_actor_capability();
    if (!token || !r.client || !r.client->status())
        return ORES_HTTP_DENIED;
    *out = r.response_handle = token;
    clear_future(*turn);
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_client_response_status(int64_t response, int64_t *out) {
    auto *r = owned_client_response(authenticated_turn(), response);
    if (!r || !out || !r->client)
        return ORES_HTTP_DENIED;
    *out = r->client->status();
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_client_response_header_count(int64_t response, int64_t name, int64_t *out) {
    auto *r = owned_client_response(authenticated_turn(), response);
    std::string_view key;
    if (!r || !out || !r->client || !string_view_of(name, key))
        return ORES_HTTP_DENIED;
    *out = 0;
    for (const auto &[field, value] : r->client->headers()) {
        (void)value;
        if (ascii_case_equal(field, key))
            ++*out;
    }
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_client_response_header_at(int64_t response, int64_t name, int64_t index,
                                                              int64_t *out) {
    auto *r = owned_client_response(authenticated_turn(), response);
    std::string_view key;
    if (!r || !out || index < 0 || !r->client || !string_view_of(name, key))
        return ORES_HTTP_DENIED;
    for (const auto &[field, value] : r->client->headers())
        if (ascii_case_equal(field, key) && index-- == 0) {
            const auto handle = ores_string_region_owned_copy(value.data(), value.size());
            if (!handle)
                return ORES_HTTP_DENIED;
            *out = handle;
            return ORES_HTTP_OK;
        }
    return ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_client_response_take_body(int64_t response, int64_t *out, int64_t *code,
                                                              int64_t *message) {
    auto *r = owned_client_response(authenticated_turn(), response, true);
    if (!r || !out || !code || !message)
        return ORES_HTTP_DENIED;
    if (r->response_closed || r->body_handle) {
        const client::Error error{client::ErrorKind::consumed, "HTTP response body already consumed"};
        return client_error_receipt(error, code, message) == ORES_HTTP_OK ? ORES_HTTP_THROW : ORES_HTTP_DENIED;
    }
    const auto token = new_actor_capability();
    if (!token)
        return ORES_HTTP_DENIED;
    *out = r->body_handle = token;
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_client_body_read_chunk(int64_t body, int64_t max_bytes, int64_t *out) {
    auto *turn = authenticated_turn();
    auto *r = owned_client_body(turn, body, true);
    if (!r || !out || turn->source.future || !r->client)
        return ORES_HTTP_DENIED;
    r->client_bytes.clear();
    r->client_error.reset();
    r->client_ready = false;
    if (r->body_closed || r->response_closed) {
        r->client_error = client::Error{client::ErrorKind::consumed, "HTTP body closed"};
        r->client_ready = true;
    } else if (max_bytes <= 0 || static_cast<uint64_t>(max_bytes) > client::max_body_chunk) {
        r->client_error = client::Error{client::ErrorKind::resource, "HTTP body chunk bound exceeded"};
        r->client_ready = true;
    } else
        r->read_limit = static_cast<size_t>(max_bytes);
    return client_future(*turn, NativeHttpFutureKind::client_read, out);
}
namespace {
int close_client(HttpActorTurn *turn, NativeHttpInvocationResources *r, int64_t *out, bool response) {
    if (!turn || !r || !out || turn->source.future || !r->client)
        return ORES_HTTP_DENIED;
    (void)r->client->close();
    r->body_closed = true;
    if (response)
        r->response_closed = true;
    r->client_ready = true;
    r->client_error.reset();
    return client_future(*turn, NativeHttpFutureKind::client_close, out);
}
} // namespace
extern "C" int32_t ores_source_http_client_body_close(int64_t body, int64_t *out) {
    auto *turn = authenticated_turn();
    return close_client(turn, owned_client_body(turn, body, true), out, false);
}
extern "C" int32_t ores_source_http_client_response_close(int64_t response, int64_t *out) {
    auto *turn = authenticated_turn();
    return close_client(turn, owned_client_response(turn, response, true), out, true);
}
extern "C" int32_t ores_source_http_exchange_respond_bytes(int64_t exchange, int64_t status, int64_t content_type,
                                                           const uint8_t *bytes, uint64_t length, int64_t *out) {
    auto *turn = owned_exchange(exchange);
    std::string_view type;
    if (!turn || !out || turn->unary || turn->source.future || turn->response.status ||
        turn->source.response_published || turn->resume_pc || !turn->claimed || !turn->accepts_response ||
        status < 200 || status > 599 || length > 1024 * 1024 || (!bytes && length) ||
        !string_view_of(content_type, type) || type.empty() || type.size() > 4096 || !valid_header_value(type))
        return ORES_HTTP_DENIED;
    try {
        turn->response = {static_cast<int>(status), std::string(type),
                          std::string(bytes ? reinterpret_cast<const char *>(bytes) : "", length)};
        return client_future(*turn, NativeHttpFutureKind::response, out);
    } catch (const std::bad_alloc &) {
        return ORES_HTTP_DENIED;
    }
}
