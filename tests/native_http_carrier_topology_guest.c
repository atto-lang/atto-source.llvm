/*
 * Smallest source HTTP guest for tests/native_http_carrier_topology.py: a
 * root that accepts and dispatches, one shared actor and one isolated actor.
 * It is written against the compiler-facing ABI so that the carrier topology
 * can be tested without a guest compiler. It is not proof of compiler output.
 */
#include "oreslang/runtime/NativeSourceHttpOperationsV1.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int oreslang_source_actor_frame_push(void);
int oreslang_source_actor_frame_store_string(int64_t value);
int oreslang_source_actor_frame_load_string(int64_t* out);
int oreslang_source_actor_frame_pop(void);
int oreslang_source_actor_frame_http_claim(int64_t ticket, int64_t* method, int64_t* target);
int oreslang_source_actor_frame_http_set_header(int64_t name, int64_t value);
int oreslang_source_actor_frame_http_body_text(int64_t* out);
int oreslang_source_actor_frame_http_respond(int64_t status, int64_t content_type, int64_t body);

enum { AFTER_PRINT = 1, AFTER_ACCEPT = 2 };

static int64_t text(const char* value) {
    return ores_string_literal(value, (int64_t)strlen(value));
}
static void init(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch) {
    (void)heap; (void)domain; (void)epoch;
}
static int64_t reply(int64_t mail, const char* mode, int echo) {
    int64_t method = 0, target = 0, body = 0;
    /* Every compiled receive roots its mail in one checked frame. */
    if (!oreslang_source_actor_frame_push() || !oreslang_source_actor_frame_store_string(mail)
            || !oreslang_source_actor_frame_load_string(&mail)
            || !oreslang_source_actor_frame_http_claim(mail, &method, &target)
            || !oreslang_source_actor_frame_http_set_header(text("X-Actor-Mode"), text(mode)))
        return -1;
    if (echo) {
        if (!oreslang_source_actor_frame_http_body_text(&body)) return -1;
    } else body = text("hello from shared actor");
    return oreslang_source_actor_frame_http_respond(200, text("text/plain; charset=utf-8"), body)
        && oreslang_source_actor_frame_pop() ? 0 : -1;
}
static int64_t receive_shared(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch, int64_t mail) {
    (void)heap; (void)domain; (void)epoch;
    return reply(mail, "shared", 0);
}
static int64_t receive_isolated(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch, int64_t mail) {
    (void)heap; (void)domain; (void)epoch;
    return reply(mail, "isolated", 1);
}
uint64_t oreslang_source_http_actor_count(void) { return 2; }
int32_t oreslang_source_http_actor_descriptor(uint64_t index, uint64_t size,
        OresSourceHttpActorDescriptorV1* out) {
    if (index > 1 || size != sizeof(*out) || !out) return 0;
    *out = (OresSourceHttpActorDescriptorV1){
        .abi_version = ORES_SOURCE_HTTP_ACTOR_ABI_V1, .struct_size = sizeof(*out),
        .name_utf8 = index ? "Isolated" : "Shared", .name_bytes = index ? 8 : 6,
        .init = init, .receive_string = index ? receive_isolated : receive_shared,
        .execution_domain = index ? ORES_SOURCE_HTTP_ISOLATED : ORES_SOURCE_HTTP_SHARED,
    };
    /* Lets the test fail the server after its receipt path has been claimed. */
    if (getenv("ATTO_TEST_INVALID_ACTOR_INVENTORY")) out->abi_version = 0;
    return 1;
}

typedef struct { OresSourceHttpHandleV1 server, shared, isolated; } Root;

static int dispatch(OresSourceHttpRootContextV1* context, const Root* root) {
    OresSourceHttpHandleV1 exchange = 0;
    OresSourceStringHandleV1 target = 0;
    const char* bytes = NULL;
    size_t size = 0;
    if (ores_source_http_accept_result(root->server, &exchange) != ORES_HTTP_OK
            || ores_source_http_root_request_begin(context) != ORES_HTTP_OK
            || ores_source_http_exchange_target(exchange, &target) != ORES_HTTP_OK
            || !ores_string_region_view(target, &bytes, &size)) return 0;
    const int echo = size == 5 && memcmp(bytes, "/echo", 5) == 0;
    return ores_source_http_handler_dispatch(echo ? root->isolated : root->shared, exchange) == ORES_HTTP_OK
        && ores_source_http_root_request_end(context) == ORES_HTTP_OK;
}
static int64_t accept_loop(OresSourceHttpRootContextV1* context, const Root* root) {
    for (;;) {
        const int32_t status = ores_source_http_server_accept(root->server, AFTER_ACCEPT);
        if (status == ORES_HTTP_AWAIT_PARKED) return ORES_SOURCE_HTTP_ROOT_SUSPENDED;
        if (status != ORES_HTTP_AWAIT_READY || !dispatch(context, root)) return ORES_SOURCE_HTTP_ROOT_FAILED;
    }
}
static Root* storage(OresSourceHttpRootContextV1* context) {
    void* out = NULL;
    return ores_source_http_root_storage(context, sizeof(Root), 16, &out) == ORES_HTTP_OK ? out : NULL;
}
int64_t oreslang_source_http_main_init(OresSourceHttpRootContextV1* context) {
    Root* root = storage(context);
    int64_t port = 0;
    char line[32];
    if (!root || ores_source_http_listen(text("127.0.0.1"), 0, 512, 65536, 10000, &root->server) != ORES_HTTP_OK
            || ores_source_http_handler(text("Shared"), &root->shared) != ORES_HTTP_OK
            || ores_source_http_handler(text("Isolated"), &root->isolated) != ORES_HTTP_OK
            || ores_source_http_server_port(root->server, &port) != ORES_HTTP_OK)
        return ORES_SOURCE_HTTP_ROOT_FAILED;
    (void)snprintf(line, sizeof line, "%lld", (long long)port);
    return ores_source_http_root_println(text(line), AFTER_PRINT) == ORES_HTTP_AWAIT_PARKED
        ? ORES_SOURCE_HTTP_ROOT_SUSPENDED : ORES_SOURCE_HTTP_ROOT_FAILED;
}
int64_t oreslang_source_http_main_resume(OresSourceHttpRootContextV1* context, int64_t pc) {
    const Root* root = storage(context);
    if (!root) return ORES_SOURCE_HTTP_ROOT_FAILED;
    if (pc == AFTER_PRINT ? ores_source_http_root_println_result() != ORES_HTTP_OK
            : pc != AFTER_ACCEPT || !dispatch(context, root)) return ORES_SOURCE_HTTP_ROOT_FAILED;
    return accept_loop(context, root);
}
void oreslang_source_http_main_retire(OresSourceHttpRootContextV1* context) { (void)context; }
