#ifndef ATTO_SOURCE_HTTP_OPERATIONS_V1_H
#define ATTO_SOURCE_HTTP_OPERATIONS_V1_H
#include <stdint.h>
#include <stddef.h>
#include "oreslang/runtime/NativeSourceHttpSupervisorV1.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Source-visible values are typed logical handles, never these native
 * pointers. Every operation checks the current authenticated scheduler
 * invocation, root/actor ownership, role, handle generation and liveness.
 * All out parameters are written only on OK/READY as documented. */
typedef int64_t OresSourceHttpHandleV1;
typedef int64_t OresSourceStringHandleV1;
enum {
    ORES_HTTP_DENIED = 0,      /* authority/cancellation/invariant failure */
    ORES_HTTP_OK = 1,
    ORES_HTTP_THROW = 2,       /* typed recoverable application/provider error */
};
enum {
    ORES_HTTP_AWAIT_DENIED = 0,
    ORES_HTTP_AWAIT_READY = 1, /* result may be consumed synchronously */
    ORES_HTTP_AWAIT_PARKED = 2,/* runtime has staged an authenticated root/actor wake */
    ORES_HTTP_AWAIT_THROW = 3,
};

/* Runtime-private compiler-owned native frame storage; context is the
 * current serialized root callback context, exact requested size/alignment
 * fixed on first acquisition, zero-initialized once. Pointer is hidden
 * from all guest types and retired with the root. Request scratch opens
 * after an accept result and retires on every dispatch/response exit.
 * Persistent root storage remains valid across scratch and carrier resumes.
 * Runtime attaches the invocation's NativeRecordRegion root holder and
 * no-output String region before these callbacks; request scratch has its
 * own record generation. The compiler retires native array scratch marks
 * and may not store scratch values into persistent root storage. */
typedef int64_t (*OresSourceHttpServeStepV1)(OresSourceHttpRootContextV1* context,
    int64_t receiver, int64_t exchange, int64_t resume_pc);
typedef void (*OresSourceHttpServeRetireV1)(OresSourceHttpRootContextV1* context);
int32_t ores_source_http_root_parent_storage(OresSourceHttpRootContextV1* context,
    uint64_t bytes, uint64_t alignment, void** storage_out);
int32_t ores_source_http_root_storage(OresSourceHttpRootContextV1* context,
    uint64_t bytes, uint64_t alignment, void** storage_out);
/* A typed scalar main return is staged once by the authenticated root.
 * Successful completion publishes its low eight bits as a POSIX exit status.
 * A failing or cancelled root follows the runtime failure policy. */
int32_t ores_source_http_root_set_exit_code(int64_t code);
int32_t ores_source_http_root_request_begin(OresSourceHttpRootContextV1* context);
int32_t ores_source_http_root_request_end(OresSourceHttpRootContextV1* context);

/* Source supervisor: actual root source configures listening and accepts
 * one exchange at a time. Runtime owns framing and wake admission, while
 * compiled Application.dispatch chooses routes and handler capabilities. */
int32_t ores_source_http_listen(OresSourceStringHandleV1 host, int64_t port,
    int64_t backlog, int64_t max_body_bytes, int64_t timeout_ms,
    OresSourceHttpHandleV1* server_out);
/* listen that also admits absolute-form targets, and authority-form for CONNECT. */
int32_t ores_source_http_listen_proxy(OresSourceStringHandleV1 host, int64_t port,
    int64_t backlog, int64_t max_body_bytes, int64_t timeout_ms,
    OresSourceHttpHandleV1* server_out);
int32_t ores_source_http_server_port(OresSourceHttpHandleV1 server, int64_t* value_out);
int32_t ores_source_http_server_active(OresSourceHttpHandleV1 server, int64_t* value_out);
int32_t ores_source_http_server_accepted(OresSourceHttpHandleV1 server, int64_t* value_out);
int32_t ores_source_http_server_completed(OresSourceHttpHandleV1 server, int64_t* value_out);
int32_t ores_source_http_server_rejected(OresSourceHttpHandleV1 server, int64_t* value_out);
int32_t ores_source_http_server_peak_active(OresSourceHttpHandleV1 server, int64_t* value_out);
int32_t ores_source_http_server_accept(OresSourceHttpHandleV1 server, int64_t resume_pc);
int32_t ores_source_http_accept_result(OresSourceHttpHandleV1 server,
    OresSourceHttpHandleV1* exchange_out);
int32_t ores_source_http_server_shutdown(OresSourceHttpHandleV1 server,
    int64_t timeout_ms, int64_t resume_pc);
int32_t ores_source_http_shutdown_result(OresSourceHttpHandleV1 server);
int32_t ores_source_http_server_shutdown_future(OresSourceHttpHandleV1 server, int64_t timeout_ms, OresSourceHttpHandleV1* future_out);
int32_t ores_source_http_server_serve(OresSourceHttpHandleV1 server, int64_t receiver,
    int64_t lanes, OresSourceHttpServeStepV1 step, OresSourceHttpServeRetireV1 retire,
    OresSourceHttpHandleV1* future_out);

/* Handler names resolve only against the validated immutable compiler
 * descriptor inventory. pooled moves/reconfigures the owned handler on
 * success; failed configuration leaves the incoming owner intact. */
int32_t ores_source_http_handler(OresSourceStringHandleV1 name,
    OresSourceHttpHandleV1* handler_out);
int32_t ores_source_http_handler_pooled(OresSourceHttpHandleV1 handler,
    int64_t pool_size, OresSourceHttpHandleV1* pooled_out);
int32_t ores_source_http_handler_isolated(OresSourceHttpHandleV1 handler, int64_t* value_out);
int32_t ores_source_http_handler_created(OresSourceHttpHandleV1 handler, int64_t* value_out);
int32_t ores_source_http_handler_reused(OresSourceHttpHandleV1 handler, int64_t* value_out);
/* Commit moves exchange write authority exactly once into the selected
 * handler incarnation's admitted mailbox. Recoverable failure leaves the
 * caller's writable exchange intact. Cancellation/denial does not create
 * another owner and runtime retires the request on invocation teardown. */
int32_t ores_source_http_handler_dispatch(OresSourceHttpHandleV1 handler,
    OresSourceHttpHandleV1 exchange);

/* Ordinary actor ingress: ticket is only the ActorMail<String>.value from
 * this authenticated receive; claim transfers the current exchange once.
 * Unary ingress exposes a read-only HttpRequest with no user-visible ticket. */
int32_t ores_source_http_actor_claim(OresSourceStringHandleV1 ticket,
    OresSourceHttpHandleV1* exchange_out);
int32_t ores_source_http_actor_request(OresSourceHttpHandleV1* request_out);
int32_t ores_source_http_unary_response(int64_t status,
    OresSourceStringHandleV1 content_type, OresSourceStringHandleV1 body,
    OresSourceHttpHandleV1* response_out);
/* Stage the returned unary response only on successful receive; runtime
 * publishes transport output only after the final authenticated frame exit. */
int32_t ores_source_http_unary_return(OresSourceHttpHandleV1 response);
int32_t ores_source_http_actor_end(void);

/* Read operations valid only on the current owned exchange/request or
 * compatible read loan. A transferred exchange retains can_respond=false
 * observation until its owning frame retires; it never regains write rights. */
int32_t ores_source_http_exchange_method(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_target(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_operation_id(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_pipeline_id(OresSourceHttpHandleV1 exchange, int64_t* value_out);
int32_t ores_source_http_exchange_contract_id(OresSourceHttpHandleV1 exchange, int64_t* value_out);
int32_t ores_source_http_exchange_path_size(OresSourceHttpHandleV1 exchange, int64_t* value_out);
int32_t ores_source_http_exchange_path_at(OresSourceHttpHandleV1 exchange, int64_t index, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_can_respond(OresSourceHttpHandleV1 exchange, int64_t* value_out);
int32_t ores_source_http_exchange_param(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_param_at(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, int64_t index, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_param_size(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, int64_t* value_out);
int32_t ores_source_http_exchange_query(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_header(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_cookie(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_request_id(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_server_timing(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out);
int32_t ores_source_http_exchange_admitted_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out);
int32_t ores_source_http_exchange_move_to_claim_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out);
int32_t ores_source_http_exchange_http_queued_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out);
int32_t ores_source_http_exchange_accept_ready_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out);

/* Writable exchange operations. The runtime checks correct role and current
 * write authority and validates protocol metadata before mutation. */
int32_t ores_source_http_exchange_set_route(OresSourceHttpHandleV1 exchange,
    OresSourceStringHandleV1 operation, int64_t pipeline, int64_t contract);
int32_t ores_source_http_exchange_add_param(OresSourceHttpHandleV1 exchange,
    OresSourceStringHandleV1 name, OresSourceStringHandleV1 value);
int32_t ores_source_http_exchange_set_header(OresSourceHttpHandleV1 exchange,
    OresSourceStringHandleV1 name, OresSourceStringHandleV1 value);
int32_t ores_source_http_exchange_respond(OresSourceHttpHandleV1 exchange,
    int64_t status, OresSourceStringHandleV1 content_type, OresSourceStringHandleV1 body,
    OresSourceHttpHandleV1* future_out);
int32_t ores_source_http_exchange_body_text(OresSourceHttpHandleV1 exchange,
    OresSourceHttpHandleV1* future_out);
int32_t ores_source_http_exchange_start(OresSourceHttpHandleV1 exchange,
    int64_t status, OresSourceStringHandleV1 content_type, OresSourceHttpHandleV1* future_out);
int32_t ores_source_http_exchange_read_chunk(OresSourceHttpHandleV1 exchange,
    int64_t max_bytes, OresSourceHttpHandleV1* future_out);
int32_t ores_source_http_exchange_write_bytes(OresSourceHttpHandleV1 exchange,
    const uint8_t* bytes, uint64_t length, OresSourceHttpHandleV1* future_out);
int32_t ores_source_http_exchange_write_text(OresSourceHttpHandleV1 exchange,
    OresSourceStringHandleV1 text, OresSourceHttpHandleV1* future_out);
int32_t ores_source_http_exchange_finish(OresSourceHttpHandleV1 exchange,
    OresSourceHttpHandleV1* future_out);
int32_t ores_source_http_exchange_abort(OresSourceHttpHandleV1 exchange);

/* Typed invocation-owned Future handles. Successful registration records
 * exactly one compiler-selected resume PC. READY can continue in the
 * current authenticated carrier segment; PARKED must return SUSPENDED.
 * take_* consumes the resolved typed result exactly once. For read_chunk,
 * runtime-owned bounded bytes are copied into compiler-owned storage only
 * after capacity and invocation checks, before publication of guest array.
 * A discarded Future cannot resurrect reply authority or stale wakeups. */
int32_t ores_source_http_future_await(OresSourceHttpHandleV1 future, int64_t resume_pc);
int32_t ores_source_http_future_take_void(OresSourceHttpHandleV1 future);
int32_t ores_source_http_future_take_string(OresSourceHttpHandleV1 future,
    OresSourceStringHandleV1* value_out);
int32_t ores_source_http_future_byte_count(OresSourceHttpHandleV1 future, uint64_t* count_out);
int32_t ores_source_http_future_take_bytes(OresSourceHttpHandleV1 future,
    uint8_t* destination, uint64_t capacity, uint64_t* count_out);
int32_t ores_source_http_future_discard(OresSourceHttpHandleV1 future);

/* Runtime readiness-backed root output. No dedicated stdout, mailbox or
 * reactor thread is created. The compiler stages this operation if output
 * may block a carrier. */
int32_t ores_source_http_root_println(OresSourceStringHandleV1 value, int64_t resume_pc);
int32_t ores_source_http_root_println_result(void);
int32_t ores_source_http_root_log(OresSourceStringHandleV1 value, int64_t resume_pc);
int32_t ores_source_http_actor_println(OresSourceStringHandleV1 value, int64_t resume_pc);
int32_t ores_source_http_actor_log(OresSourceStringHandleV1 value, int64_t resume_pc);
int32_t ores_source_http_actor_println_result(void);

#ifdef __cplusplus
}
#endif
#endif
