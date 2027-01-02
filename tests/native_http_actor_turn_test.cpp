#include "oreslang/runtime/NativeHttpActorTurn.hpp"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include <cassert>
#include <cstdint>

using namespace oreslang::runtime;

extern "C" int oreslang_source_actor_frame_push();
extern "C" int oreslang_source_actor_frame_pop();
extern "C" int oreslang_source_actor_frame_store_string(std::int64_t);
extern "C" int oreslang_source_actor_frame_load_string(std::int64_t*);

struct Fixture {
    OresNativeActorScheduler* scheduler = nullptr;
    OresNativeActorRef actor{};
    OresActorI64Heap* heap = nullptr;
    OresNativeActorLogicalFramesV1* frames = nullptr;
    NativeHttpExchange exchange;
    std::string prior_ticket;
};
static thread_local Fixture* current;
static thread_local bool reject;
static thread_local bool invalid_body;
static thread_local std::uint64_t unary_case;

static std::int64_t text(std::string_view bytes) {
    const auto result = ores_string_literal(bytes.data(), bytes.size());
    assert(result);
    return result;
}

static std::int64_t receive(OresActorI64Heap*, std::uint64_t, std::uint64_t, std::int64_t incoming) {
    std::int64_t ticket = 0, method = -11, target = -12;
    assert(oreslang_source_actor_frame_push());
    assert(oreslang_source_actor_frame_store_string(incoming));
    assert(oreslang_source_actor_frame_load_string(&ticket));

    assert(!oreslang_source_actor_frame_http_claim_unary(&method, &target));
    assert(!oreslang_source_actor_frame_http_return(200, text("text/plain"), text("wrong role")));
    assert(!oreslang_source_actor_frame_http_end_after_response());
    assert(!oreslang_source_actor_frame_http_set_header(text("X-Preclaim"), text("denied")));
    std::int64_t body = -15;
    assert(!oreslang_source_actor_frame_http_body_text(&body));
    assert(!oreslang_source_actor_frame_http_respond(200, text("text/plain"), text("denied")));
    assert(!oreslang_source_actor_frame_http_claim(text("different ticket"), &method, &target));
    if (!current->prior_ticket.empty())
        assert(!oreslang_source_actor_frame_http_claim(text(current->prior_ticket), &method, &target));
    assert(method == -11 && target == -12);
    if (reject) {
        assert(oreslang_source_actor_frame_pop());
        return 0;
    }

    assert(oreslang_source_actor_frame_http_claim(ticket, &method, &target));
    assert(!oreslang_source_actor_frame_http_end_after_response());
    assert(ores_string_equal(method, text("GET")));
    assert(ores_string_equal(target, text("/test")));
    if (invalid_body) {
        assert(!oreslang_source_actor_frame_http_body_text(&body) && body == -15);
        assert(oreslang_source_actor_frame_pop());
        return 0;
    }
    assert(oreslang_source_actor_frame_http_body_text(&body));
    assert(ores_string_equal(body, text("request body")));
    assert(!oreslang_source_actor_frame_http_body_text(&body));
    std::int64_t duplicate_method = -13, duplicate_target = -14;
    assert(!oreslang_source_actor_frame_http_claim(ticket, &duplicate_method, &duplicate_target));
    assert(duplicate_method == -13 && duplicate_target == -14);

    assert(oreslang_source_actor_frame_http_set_header(text("X-Proof"), text("old")));
    assert(oreslang_source_actor_frame_http_set_header(text("x-proof"), text("new")));
    assert(!oreslang_source_actor_frame_http_set_header(text("Content-Length"), text("0")));
    assert(!oreslang_source_actor_frame_http_set_header(text("X-Invalid"), text("line\r\nbreak")));
    assert(!oreslang_source_actor_frame_http_respond(199, text("text/plain"), text("bad status")));
    assert(!oreslang_source_actor_frame_http_respond(200, text("text/plain\r\nInjected: yes"), text("bad type")));
    assert(oreslang_source_actor_frame_http_respond(201, text("text/plain; charset=utf-8"), text("ready")));
    assert(!oreslang_source_actor_frame_http_respond(200, text("text/plain"), text("duplicate")));
    assert(oreslang_source_actor_frame_http_end_after_response());
    assert(!oreslang_source_actor_frame_http_end_after_response());
    assert(!oreslang_source_actor_frame_http_set_header(text("X-Late"), text("denied")));
    const char* bytes = nullptr;
    std::size_t length = 0;
    assert(ores_string_region_view(ticket, &bytes, &length));
    current->prior_ticket.assign(bytes, length);
    assert(oreslang_source_actor_frame_pop());
    return 42;
}

static std::int64_t receive_unary(OresActorI64Heap*, std::uint64_t,
        std::uint64_t, std::int64_t incoming) {
    std::int64_t method = 0, target = 0, body = 0, envelope = 0;
    assert(oreslang_source_actor_frame_push());
    assert(oreslang_source_actor_frame_store_string(incoming));
    assert(oreslang_source_actor_frame_load_string(&envelope));
    assert(!oreslang_source_actor_frame_http_claim(envelope, &method, &target));
    assert(oreslang_source_actor_frame_http_claim_unary(&method, &target));
    assert(!oreslang_source_actor_frame_http_claim_unary(&method, &target));
    assert(ores_string_equal(method, text("GET")) && ores_string_equal(target, text("/test")));
    assert(oreslang_source_actor_frame_http_body_text(&body));
    assert(ores_string_equal(body, text("request body")));
    assert(!oreslang_source_actor_frame_http_respond(200, text("text/plain"), body));
    assert(!oreslang_source_actor_frame_http_set_header(text("X-Extra"), text("denied")));
    assert(!oreslang_source_actor_frame_http_end_after_response());
    if (unary_case != 6) {
        assert(oreslang_source_actor_frame_http_return(202, text("text/plain"), body));
        assert(!oreslang_source_actor_frame_http_return(202, text("text/plain"), body));
        assert(!oreslang_source_actor_frame_http_end_after_response());
    }
    // A staged success must be discarded if the callback's runtime fails.
    if (unary_case == 7) assert(!ores_string_literal(nullptr, 1));
    assert(oreslang_source_actor_frame_pop());
    return 42;
}

static void deliver(void* opaque, std::size_t slot, std::uint64_t payload) {
    auto& fixture = *static_cast<Fixture*>(opaque);
    const auto token = fixture.exchange.token();
    const auto turn = ores_actor_i64_heap_enter(fixture.heap, slot + 1, fixture.actor.generation);
    current = &fixture;
    reject = payload == 2;
    invalid_body = payload == 4;
    unary_case = payload >= 5 ? payload : 0;
    NativeHttpResponseHeaders headers{{"before", "unchanged"}};
    NativeHttpTextResponse response{503, "text/plain", "unchanged"};
    std::int64_t result = -17;

    auto wrong_actor = token;
    ++wrong_actor.actor.generation;
    assert(invoke_native_http_actor(fixture.scheduler, fixture.exchange, wrong_actor, fixture.frames,
        fixture.heap, turn, receive, {"GET", "/test", {}}, headers, &result)
        == NativeHttpActorResult::rejected);
    assert(result == -17 && headers.front().first == "before");
    const auto outcome = invoke_native_http_actor(fixture.scheduler, fixture.exchange, token, fixture.frames,
        fixture.heap, turn, unary_case ? receive_unary : receive,
        {"GET", "/test", invalid_body ? "\xc0\xaf" : "request body"},
        headers, &result, &response, unary_case != 0);
    if (unary_case) {
        if (unary_case == 5) {
            assert(outcome == NativeHttpActorResult::completed && result == 42);
            assert(headers.empty() && response.status == 202 && response.body == "request body");
        } else {
            assert(outcome == NativeHttpActorResult::rejected && result == -17);
            assert(headers.front().first == "before" && response.status == 503 && response.body == "unchanged");
        }
        assert(fixture.exchange.complete(token));
    } else if (reject) {
        assert(outcome == NativeHttpActorResult::rejected && result == -17 && headers.front().first == "before");
        assert(response.status == 503 && response.body == "unchanged" && !response.end_actor_after_response);
        assert(fixture.exchange.reject_unclaimed(token));
    } else if (invalid_body) {
        assert(outcome == NativeHttpActorResult::invalid_body_text);
        assert(result == -17 && headers.front().first == "before" && response.status == 503 && !response.end_actor_after_response);
        assert(fixture.exchange.complete(token));
    } else {
        assert(outcome == NativeHttpActorResult::completed && result == 42);
        assert(headers.size() == 1 && headers.front().first == "x-proof" && headers.front().second == "new");
        assert(response.status == 201 && response.content_type == "text/plain; charset=utf-8");
        assert(response.body == "ready" && response.end_actor_after_response);
        assert(fixture.exchange.complete(token));
    }
    assert(!ores_string_region_is_healthy());
    current = nullptr;
    ores_actor_i64_heap_leave(fixture.heap, turn);
}

int main() {
    Fixture fixture;
    fixture.scheduler = ores_native_actor_scheduler_open(1, 4, 1, deliver, &fixture);
    assert(fixture.scheduler);
    fixture.actor = ores_native_actor_scheduler_spawn(fixture.scheduler, 0);
    assert(fixture.actor.scheduler_domain);
    fixture.heap = ores_actor_i64_heap_open(1, fixture.actor.generation, 1);
    fixture.frames = ores_logical_frames_v1_open(1, fixture.actor.generation, 1, 16, 64);
    assert(fixture.heap && fixture.frames);
    for (std::uint64_t n = 1; n <= 7; ++n) {
        assert(fixture.exchange.enqueue(fixture.actor));
        const auto token = fixture.exchange.token();
        assert(ores_native_actor_scheduler_try_send(fixture.scheduler, fixture.actor, n) == ORES_NATIVE_SEND_ACCEPTED);
        assert(ores_native_actor_scheduler_drain(fixture.scheduler));
        assert(fixture.exchange.reclaim(token));
    }
    ores_native_actor_scheduler_retire(fixture.scheduler);
    assert(ores_native_actor_scheduler_try_destroy(fixture.scheduler));
    assert(ores_logical_frames_v1_close(fixture.frames));
    ores_actor_i64_heap_retire(fixture.heap);
    assert(ores_actor_i64_heap_try_destroy(fixture.heap));
}
