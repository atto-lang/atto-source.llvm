#include "oreslang/runtime/NativeHttpActorTurn.hpp"
#include "oreslang/runtime/NativeSourceHttpOperationsV1.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <thread>

using namespace oreslang::runtime;

extern "C" int oreslang_source_actor_frame_push();
extern "C" int oreslang_source_actor_frame_pop();
extern "C" int oreslang_source_actor_frame_store_string(int64_t);
extern "C" int oreslang_source_actor_frame_load_string(int64_t*);
// This harness has no root lane; public operations must consequently
// authenticate the actual scheduler DATA or WAKE invocation.
extern "C" int ores_source_http_root_is_current() { return 0; }
// The root provider would be a separate authenticated guest lane. In this
// actor-only harness any call into it is a test failure.
extern "C" int32_t ores_source_http_root_exchange_method(OresSourceHttpHandleV1, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_target(OresSourceHttpHandleV1, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_operation_id(OresSourceHttpHandleV1, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_pipeline_id(OresSourceHttpHandleV1, int64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_contract_id(OresSourceHttpHandleV1, int64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_path_size(OresSourceHttpHandleV1, int64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_path_at(OresSourceHttpHandleV1, int64_t, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_can_respond(OresSourceHttpHandleV1, int64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_param(OresSourceHttpHandleV1, OresSourceStringHandleV1, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_param_at(OresSourceHttpHandleV1, OresSourceStringHandleV1, int64_t, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_param_size(OresSourceHttpHandleV1, OresSourceStringHandleV1, int64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_query(OresSourceHttpHandleV1, OresSourceStringHandleV1, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_header(OresSourceHttpHandleV1, OresSourceStringHandleV1, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_cookie(OresSourceHttpHandleV1, OresSourceStringHandleV1, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_request_id(OresSourceHttpHandleV1, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_server_timing(OresSourceHttpHandleV1, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_admitted_ns(OresSourceHttpHandleV1, int64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_move_to_claim_ns(OresSourceHttpHandleV1, int64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_http_queued_ns(OresSourceHttpHandleV1, int64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_accept_ready_ns(OresSourceHttpHandleV1, int64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_set_route(OresSourceHttpHandleV1, OresSourceStringHandleV1, int64_t, int64_t) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_add_param(OresSourceHttpHandleV1, OresSourceStringHandleV1, OresSourceStringHandleV1) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_set_header(OresSourceHttpHandleV1, OresSourceStringHandleV1, OresSourceStringHandleV1) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_respond(OresSourceHttpHandleV1, int64_t, OresSourceStringHandleV1, OresSourceStringHandleV1, OresSourceHttpHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_body_text(OresSourceHttpHandleV1, OresSourceHttpHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_start(OresSourceHttpHandleV1, int64_t, OresSourceStringHandleV1, OresSourceHttpHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_read_chunk(OresSourceHttpHandleV1, int64_t, OresSourceHttpHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_write_bytes(OresSourceHttpHandleV1, const uint8_t*, uint64_t, OresSourceHttpHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_write_text(OresSourceHttpHandleV1, OresSourceStringHandleV1, OresSourceHttpHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_finish(OresSourceHttpHandleV1, OresSourceHttpHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_exchange_abort(OresSourceHttpHandleV1) { std::abort(); }
extern "C" int32_t ores_source_http_root_future_await(OresSourceHttpHandleV1, int64_t) { std::abort(); }
extern "C" int32_t ores_source_http_root_future_take_void(OresSourceHttpHandleV1) { std::abort(); }
extern "C" int32_t ores_source_http_root_future_take_string(OresSourceHttpHandleV1, OresSourceStringHandleV1*) { std::abort(); }
extern "C" int32_t ores_source_http_root_future_byte_count(OresSourceHttpHandleV1, uint64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_future_take_bytes(OresSourceHttpHandleV1, uint8_t*, uint64_t, uint64_t*) { std::abort(); }
extern "C" int32_t ores_source_http_root_future_discard(OresSourceHttpHandleV1) { std::abort(); }

struct Invocation {
    NativeHttpExchange exchange;
    NativeHttpRequestMetadata metadata;
    std::unique_ptr<NativeHttpSuspension> pending;
    OresNativeRetainedDataTicket retained{};
    OresNativeWakeTicket wake{};
    int64_t exchange_handle = 0;
    int64_t response_future = 0;
};

struct Fixture {
    OresNativeActorScheduler* scheduler = nullptr;
    OresNativeActorRef actor{};
    OresActorI64Heap* heap = nullptr;
    OresNativeActorLogicalFramesV1* frames = nullptr;
    std::array<Invocation, 2> calls;
    std::atomic<unsigned> started{0}, completed{0};
};

static thread_local Invocation* current;
static std::int64_t text(std::string_view bytes) {
    const auto value = ores_string_literal(bytes.data(), bytes.size());
    assert(value);
    return value;
}

static std::int64_t receive(OresActorI64Heap*, std::uint64_t, std::uint64_t, std::int64_t incoming) {
    assert(oreslang_source_actor_frame_push());
    int64_t exchange = -1, value = -2, future = -3, ticket = 0;
    assert(oreslang_source_actor_frame_store_string(incoming));
    assert(oreslang_source_actor_frame_load_string(&ticket));
    assert(ores_source_http_actor_claim(text("forged"), &exchange) == ORES_HTTP_DENIED && exchange == -1);
    assert(ores_source_http_actor_request(&exchange) == ORES_HTTP_DENIED && exchange == -1);
    assert(ores_source_http_actor_claim(ticket, &exchange) == ORES_HTTP_OK);
    assert(ores_source_http_actor_claim(ticket, &value) == ORES_HTTP_DENIED && value == -2);
    assert(ores_source_http_exchange_method(exchange, &value) == ORES_HTTP_OK && ores_string_equal(value, text("POST")));
    assert(ores_source_http_exchange_method(exchange + 100, &value) == ORES_HTTP_DENIED);
    assert(ores_source_http_exchange_operation_id(exchange, &value) == ORES_HTTP_OK && ores_string_equal(value, text("echo")));
    assert(ores_source_http_exchange_path_size(exchange, &value) == ORES_HTTP_OK && value == 2);
    assert(ores_source_http_exchange_path_at(exchange, 1, &value) == ORES_HTTP_OK && ores_string_equal(value, text("id")));
    assert(ores_source_http_exchange_param_size(exchange, text("key"), &value) == ORES_HTTP_OK && value == 2);
    assert(ores_source_http_exchange_param_at(exchange, text("key"), 1, &value) == ORES_HTTP_OK && ores_string_equal(value, text("second")));
    assert(ores_source_http_exchange_header(exchange, text("X-PROOF"), &value) == ORES_HTTP_OK && ores_string_equal(value, text("input")));
    assert(ores_source_http_exchange_query(exchange, text("search"), &value) == ORES_HTTP_OK && ores_string_equal(value, text("word")));
    assert(ores_source_http_exchange_cookie(exchange, text("token"), &value) == ORES_HTTP_OK && ores_string_equal(value, text("opaque")));
    assert(ores_source_http_exchange_can_respond(exchange, &value) == ORES_HTTP_OK && value == 1);
    assert(ores_source_http_exchange_set_header(exchange, text("X-Actor"), text("yes")) == ORES_HTTP_OK);
    assert(ores_source_http_exchange_body_text(exchange, &future) == ORES_HTTP_OK);
    assert(ores_source_http_future_take_string(future, &value) == ORES_HTTP_DENIED);
    assert(ores_source_http_future_await(future + 50, 2) == ORES_HTTP_AWAIT_DENIED);
    assert(ores_source_http_future_await(future, 2) == ORES_HTTP_AWAIT_READY);
    assert(ores_source_http_future_await(future, 2) == ORES_HTTP_AWAIT_DENIED);
    assert(ores_source_http_future_take_string(future, &value) == ORES_HTTP_OK);
    assert(ores_string_equal(value, text("request")));
    assert(ores_source_http_future_take_string(future, &value) == ORES_HTTP_DENIED);
    assert(ores_source_http_exchange_respond(exchange, 202, text("text/plain"), value, &future) == ORES_HTTP_OK);
    assert(ores_source_http_future_take_void(future) == ORES_HTTP_DENIED);
    assert(ores_source_http_exchange_can_respond(exchange, &value) == ORES_HTTP_OK && value == 0);
    assert(ores_source_http_exchange_set_header(exchange, text("X-Late"), text("no")) == ORES_HTTP_DENIED);
    assert(oreslang_source_actor_frame_http_store_local(0, exchange));
    assert(oreslang_source_actor_frame_http_store_local(1, future));
    current->exchange_handle = exchange;
    current->response_future = future;
    assert(ores_source_http_future_await(future, 4) == ORES_HTTP_AWAIT_PARKED);
    assert(ores_source_http_future_take_void(future) == ORES_HTTP_DENIED);
    assert(oreslang_source_actor_frame_pop());
    return 0;
}

static std::int64_t resume(OresActorI64Heap*, std::uint64_t, std::uint64_t, std::int64_t pc) {
    assert(pc == 4);
    assert(oreslang_source_actor_frame_push());
    int64_t exchange = 0, future = 0, value = 0;
    assert(oreslang_source_actor_frame_http_load_local(0, &exchange));
    assert(oreslang_source_actor_frame_http_load_local(1, &future));
    assert(exchange == current->exchange_handle && future == current->response_future);
    assert(ores_source_http_future_take_void(future + 1) == ORES_HTTP_DENIED);
    assert(ores_source_http_future_take_void(future) == ORES_HTTP_OK);
    assert(ores_source_http_future_take_void(future) == ORES_HTTP_DENIED);
    assert(ores_source_http_exchange_can_respond(exchange, &value) == ORES_HTTP_OK && value == 0);
    assert(ores_source_http_exchange_respond(exchange, 200, text("text/plain"), text("bad"), &value) == ORES_HTTP_DENIED);
    assert(ores_source_http_actor_end() == ORES_HTTP_OK);
    assert(ores_source_http_actor_end() == ORES_HTTP_DENIED);
    assert(oreslang_source_actor_frame_pop());
    return 0;
}

static void data(void* raw, size_t slot, uint64_t payload) {
    auto& fixture = *static_cast<Fixture*>(raw);
    auto& call = fixture.calls.at(payload - 1);
    current = &call;
    auto turn = ores_actor_i64_heap_enter(fixture.heap, slot + 1, fixture.actor.generation);
    NativeHttpResponseHeaders headers{{"x-root", "preserve"}};
    NativeHttpTextResponse response;
    int64_t result = -1;
    const auto received = invoke_native_http_actor(fixture.scheduler, call.exchange, call.exchange.token(),
        fixture.frames, fixture.heap, turn, receive, {"POST", "/echo/id", "request", &call.metadata},
        headers, &result, &response, false, &call.pending);
    if (received != NativeHttpActorResult::response_suspended)
        std::fprintf(stderr, "HTTP source invoke outcome=%d result=%lld phase=%d exchange=%lld future=%lld\n",
                     static_cast<int>(received), static_cast<long long>(result),
                     static_cast<int>(call.exchange.phase()), static_cast<long long>(call.exchange_handle),
                     static_cast<long long>(call.response_future));
    assert(received == NativeHttpActorResult::response_suspended);
    assert(call.pending && call.pending->awaiting_response && result == 0);
    assert(response.status == 202 && response.body == "request" && !response.end_actor_after_response);
    assert(headers.size() == 2 && headers[0].first == "x-root" && headers[1].first == "x-actor");
    assert(ores_native_actor_scheduler_reserve_wake(fixture.scheduler, fixture.actor, fixture.actor,
        payload, 1, 1, payload, &call.wake));
    assert(ores_native_actor_scheduler_transfer_wake(fixture.scheduler, call.wake));
    assert(ores_native_actor_scheduler_retain_current_data(fixture.scheduler, &call.retained));
    assert(call.pending->execution_id == call.retained.execution_id);
    assert(call.exchange.complete(call.exchange.token()));
    ores_actor_i64_heap_leave(fixture.heap, turn);
    current = nullptr;
    fixture.started.fetch_or(1u << (payload - 1), std::memory_order_release);
}

static void wake(void* raw, size_t slot, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
    auto& fixture = *static_cast<Fixture*>(raw);
    assert(outcome == ORES_NATIVE_WAKE_READY);
    const auto index = ticket.continuation_slot - 1;
    auto& call = fixture.calls.at(index);
    current = &call;
    auto turn = ores_actor_i64_heap_enter(fixture.heap, slot + 1, fixture.actor.generation);
    NativeHttpResponseHeaders headers;
    NativeHttpTextResponse response;
    int64_t result = -1;
    // Even another retained DATA credit of the same live actor cannot resume
    // this exchange's saved invocation or consume its Future.
    if (index == 1)
        assert(resume_native_http_actor(fixture.scheduler, call.exchange, ticket,
            fixture.calls[0].retained, fixture.frames, fixture.heap, turn, resume,
            call.pending, headers, &result, &response) == NativeHttpActorResult::rejected);
    assert(resume_native_http_actor(fixture.scheduler, call.exchange, ticket, call.retained,
        fixture.frames, fixture.heap, turn, resume, call.pending, headers, &result, &response)
        == NativeHttpActorResult::completed);
    assert(!call.pending && result == 0 && response.status == 0 && response.end_actor_after_response);
    assert(ores_native_actor_scheduler_complete_retained_data(fixture.scheduler, call.retained));
    ores_actor_i64_heap_leave(fixture.heap, turn);
    current = nullptr;
    fixture.completed.fetch_or(1u << index, std::memory_order_release);
}

static void wait_mask(std::atomic<unsigned>& mask, unsigned expected) {
    for (unsigned i = 0; i < 5000 && mask.load(std::memory_order_acquire) != expected; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(mask.load(std::memory_order_acquire) == expected);
}

int main() {
    Fixture fixture;
    int64_t denied = -1;
    assert(ores_source_http_exchange_method(1, &denied) == ORES_HTTP_DENIED && denied == -1);
    fixture.scheduler = ores_native_actor_scheduler_open_with_wakes(1, 8, 2, data, nullptr, nullptr, wake, &fixture);
    assert(fixture.scheduler);
    fixture.actor = ores_native_actor_scheduler_spawn_with_receive_limit(fixture.scheduler, 0, 2);
    assert(fixture.actor.scheduler_domain);
    fixture.heap = ores_actor_i64_heap_open(1, fixture.actor.generation, 1);
    fixture.frames = ores_logical_frames_v1_open(1, fixture.actor.generation, 1, 16, 64);
    assert(fixture.heap && fixture.frames);
    for (std::size_t i = 0; i < fixture.calls.size(); ++i) {
        auto& call = fixture.calls[i];
        call.metadata.path = {"echo", "id"};
        call.metadata.operation_id = "echo";
        call.metadata.params = {{"key", "first"}, {"key", "second"}};
        call.metadata.headers = {{"x-proof", "input"}, {"cookie", "other=42; token=opaque"}};
        call.metadata.query = {{"search", "word"}};
        assert(call.exchange.enqueue(fixture.actor));
        assert(ores_native_actor_scheduler_send(fixture.scheduler, fixture.actor, i + 1));
    }
    wait_mask(fixture.started, 3);
    assert(fixture.calls[0].exchange_handle != fixture.calls[1].exchange_handle);
    assert(fixture.calls[0].response_future != fixture.calls[1].response_future);
    assert(ores_native_actor_scheduler_publish_wake(fixture.scheduler, fixture.calls[1].wake, ORES_NATIVE_WAKE_READY)
        == ORES_NATIVE_WAKE_PUBLISHED);
    wait_mask(fixture.completed, 2);
    assert(ores_native_actor_scheduler_publish_wake(fixture.scheduler, fixture.calls[0].wake, ORES_NATIVE_WAKE_READY)
        == ORES_NATIVE_WAKE_PUBLISHED);
    wait_mask(fixture.completed, 3);
    assert(ores_native_actor_scheduler_drain(fixture.scheduler));
    for (auto& call : fixture.calls) assert(call.exchange.reclaim(call.exchange.token()));
    ores_native_actor_scheduler_retire(fixture.scheduler);
    assert(ores_native_actor_scheduler_try_destroy(fixture.scheduler));
    assert(ores_logical_frames_v1_close(fixture.frames));
    ores_actor_i64_heap_retire(fixture.heap);
    assert(ores_actor_i64_heap_try_destroy(fixture.heap));
}
