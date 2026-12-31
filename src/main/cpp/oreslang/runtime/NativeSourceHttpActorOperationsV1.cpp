// Shared public dispatch for source-mode hosted HTTP. Legacy handwritten
// actor objects still link against NativeHttpActorTurn alone.
#include "oreslang/runtime/NativeSourceHttpOperationsV1.h"

#if defined(__APPLE__)
#define ORES_HTTP_OPTIONAL __attribute__((weak_import))
#else
#define ORES_HTTP_OPTIONAL __attribute__((weak))
#endif

extern "C" int ores_source_http_root_is_current(void);
extern "C" int32_t ores_source_http_root_exchange_method(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_method(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_target(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_target(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_operation_id(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_operation_id(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_pipeline_id(OresSourceHttpHandleV1 exchange, int64_t* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_pipeline_id(OresSourceHttpHandleV1 exchange, int64_t* value_out);
extern "C" int32_t ores_source_http_root_exchange_contract_id(OresSourceHttpHandleV1 exchange, int64_t* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_contract_id(OresSourceHttpHandleV1 exchange, int64_t* value_out);
extern "C" int32_t ores_source_http_root_exchange_path_size(OresSourceHttpHandleV1 exchange, int64_t* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_path_size(OresSourceHttpHandleV1 exchange, int64_t* value_out);
extern "C" int32_t ores_source_http_root_exchange_path_at(OresSourceHttpHandleV1 exchange, int64_t index, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_path_at(OresSourceHttpHandleV1 exchange, int64_t index, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_can_respond(OresSourceHttpHandleV1 exchange, int64_t* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_can_respond(OresSourceHttpHandleV1 exchange, int64_t* value_out);
extern "C" int32_t ores_source_http_root_exchange_param(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_param(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_param_at(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, int64_t index, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_param_at(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, int64_t index, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_param_size(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, int64_t* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_param_size(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, int64_t* value_out);
extern "C" int32_t ores_source_http_root_exchange_query(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_query(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_header(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_header(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_cookie(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_cookie(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_request_id(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_request_id(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_server_timing(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_server_timing(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_exchange_admitted_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_admitted_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out);
extern "C" int32_t ores_source_http_root_exchange_move_to_claim_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_move_to_claim_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out);
extern "C" int32_t ores_source_http_root_exchange_http_queued_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_http_queued_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out);
extern "C" int32_t ores_source_http_root_exchange_accept_ready_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_accept_ready_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out);
extern "C" int32_t ores_source_http_root_exchange_set_route(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 operation, int64_t pipeline, int64_t contract) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_root_exchange_add_param(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1 value) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_root_exchange_set_header(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1 value) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_set_header(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1 value);
extern "C" int32_t ores_source_http_root_exchange_respond(OresSourceHttpHandleV1 exchange, int64_t status, OresSourceStringHandleV1 content_type, OresSourceStringHandleV1 body, OresSourceHttpHandleV1* future_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_respond(OresSourceHttpHandleV1 exchange, int64_t status, OresSourceStringHandleV1 content_type, OresSourceStringHandleV1 body, OresSourceHttpHandleV1* future_out);
extern "C" int32_t ores_source_http_root_exchange_body_text(OresSourceHttpHandleV1 exchange, OresSourceHttpHandleV1* future_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_exchange_body_text(OresSourceHttpHandleV1 exchange, OresSourceHttpHandleV1* future_out);
extern "C" int32_t ores_source_http_root_exchange_start(OresSourceHttpHandleV1 exchange, int64_t status, OresSourceStringHandleV1 content_type, OresSourceHttpHandleV1* future_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_root_exchange_read_chunk(OresSourceHttpHandleV1 exchange, int64_t max_bytes, OresSourceHttpHandleV1* future_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_root_exchange_write_bytes(OresSourceHttpHandleV1 exchange, const uint8_t* bytes, uint64_t length, OresSourceHttpHandleV1* future_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_root_exchange_write_text(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 text, OresSourceHttpHandleV1* future_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_root_exchange_finish(OresSourceHttpHandleV1 exchange, OresSourceHttpHandleV1* future_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_root_exchange_abort(OresSourceHttpHandleV1 exchange) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_root_future_await(OresSourceHttpHandleV1 future, int64_t resume_pc) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_future_await(OresSourceHttpHandleV1 future, int64_t resume_pc);
extern "C" int32_t ores_source_http_root_future_take_void(OresSourceHttpHandleV1 future) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_future_take_void(OresSourceHttpHandleV1 future);
extern "C" int32_t ores_source_http_root_future_take_string(OresSourceHttpHandleV1 future, OresSourceStringHandleV1* value_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_future_take_string(OresSourceHttpHandleV1 future, OresSourceStringHandleV1* value_out);
extern "C" int32_t ores_source_http_root_future_byte_count(OresSourceHttpHandleV1 future, uint64_t* count_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_root_future_take_bytes(OresSourceHttpHandleV1 future, uint8_t* destination, uint64_t capacity, uint64_t* count_out) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_root_future_discard(OresSourceHttpHandleV1 future) ORES_HTTP_OPTIONAL;
extern "C" int32_t ores_source_http_actor_impl_future_discard(OresSourceHttpHandleV1 future);
extern "C" int32_t ores_source_http_actor_impl_claim(int64_t ticket, int64_t* exchange_out);
extern "C" int32_t ores_source_http_actor_impl_request(int64_t* request_out);
extern "C" int32_t ores_source_http_actor_impl_unary_response(int64_t status, int64_t content_type, int64_t body, int64_t* response_out);
extern "C" int32_t ores_source_http_actor_impl_unary_return(int64_t response);
extern "C" int32_t ores_source_http_actor_impl_end(void);

extern "C" int32_t ores_source_http_actor_impl_exchange_start(int64_t exchange, int64_t status, int64_t content_type, int64_t* out);
extern "C" int32_t ores_source_http_actor_impl_exchange_read_chunk(int64_t exchange, int64_t max_bytes, int64_t* out);
extern "C" int32_t ores_source_http_actor_impl_exchange_write_bytes(int64_t exchange, const uint8_t* bytes, uint64_t length, int64_t* out);
extern "C" int32_t ores_source_http_actor_impl_exchange_write_text(int64_t exchange, int64_t text, int64_t* out);
extern "C" int32_t ores_source_http_actor_impl_exchange_finish(int64_t exchange, int64_t* out);
extern "C" int32_t ores_source_http_actor_impl_exchange_abort(int64_t exchange);
extern "C" int32_t ores_source_http_actor_impl_future_byte_count(int64_t future, uint64_t* out);
extern "C" int32_t ores_source_http_actor_impl_future_take_bytes(int64_t future, uint8_t* destination, uint64_t capacity, uint64_t* out);
#undef ORES_HTTP_OPTIONAL

extern "C" int32_t ores_source_http_actor_claim(int64_t ticket, int64_t* exchange_out) {
    if (ores_source_http_root_is_current()) return ORES_HTTP_DENIED;
    return ores_source_http_actor_impl_claim(ticket, exchange_out);
}

extern "C" int32_t ores_source_http_actor_request(int64_t* request_out) {
    if (ores_source_http_root_is_current()) return ORES_HTTP_DENIED;
    return ores_source_http_actor_impl_request(request_out);
}

extern "C" int32_t ores_source_http_unary_response(int64_t status, int64_t content_type, int64_t body, int64_t* response_out) {
    if (ores_source_http_root_is_current()) return ORES_HTTP_DENIED;
    return ores_source_http_actor_impl_unary_response(status, content_type, body, response_out);
}

extern "C" int32_t ores_source_http_unary_return(int64_t response) {
    if (ores_source_http_root_is_current()) return ORES_HTTP_DENIED;
    return ores_source_http_actor_impl_unary_return(response);
}

extern "C" int32_t ores_source_http_actor_end(void) {
    if (ores_source_http_root_is_current()) return ORES_HTTP_DENIED;
    return ores_source_http_actor_impl_end();
}

extern "C" int32_t ores_source_http_exchange_method(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_method) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_method(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_method(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_target(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_target) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_target(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_target(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_operation_id(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_operation_id) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_operation_id(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_operation_id(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_pipeline_id(OresSourceHttpHandleV1 exchange, int64_t* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_pipeline_id) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_pipeline_id(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_pipeline_id(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_contract_id(OresSourceHttpHandleV1 exchange, int64_t* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_contract_id) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_contract_id(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_contract_id(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_path_size(OresSourceHttpHandleV1 exchange, int64_t* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_path_size) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_path_size(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_path_size(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_path_at(OresSourceHttpHandleV1 exchange, int64_t index, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_path_at) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_path_at(exchange, index, value_out);
    }
    return ores_source_http_actor_impl_exchange_path_at(exchange, index, value_out);
}

extern "C" int32_t ores_source_http_exchange_can_respond(OresSourceHttpHandleV1 exchange, int64_t* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_can_respond) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_can_respond(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_can_respond(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_param(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_param) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_param(exchange, name, value_out);
    }
    return ores_source_http_actor_impl_exchange_param(exchange, name, value_out);
}

extern "C" int32_t ores_source_http_exchange_param_at(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, int64_t index, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_param_at) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_param_at(exchange, name, index, value_out);
    }
    return ores_source_http_actor_impl_exchange_param_at(exchange, name, index, value_out);
}

extern "C" int32_t ores_source_http_exchange_param_size(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, int64_t* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_param_size) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_param_size(exchange, name, value_out);
    }
    return ores_source_http_actor_impl_exchange_param_size(exchange, name, value_out);
}

extern "C" int32_t ores_source_http_exchange_query(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_query) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_query(exchange, name, value_out);
    }
    return ores_source_http_actor_impl_exchange_query(exchange, name, value_out);
}

extern "C" int32_t ores_source_http_exchange_header(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_header) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_header(exchange, name, value_out);
    }
    return ores_source_http_actor_impl_exchange_header(exchange, name, value_out);
}

extern "C" int32_t ores_source_http_exchange_cookie(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_cookie) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_cookie(exchange, name, value_out);
    }
    return ores_source_http_actor_impl_exchange_cookie(exchange, name, value_out);
}

extern "C" int32_t ores_source_http_exchange_request_id(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_request_id) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_request_id(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_request_id(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_server_timing(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_server_timing) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_server_timing(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_server_timing(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_admitted_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_admitted_ns) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_admitted_ns(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_admitted_ns(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_move_to_claim_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_move_to_claim_ns) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_move_to_claim_ns(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_move_to_claim_ns(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_http_queued_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_http_queued_ns) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_http_queued_ns(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_http_queued_ns(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_accept_ready_ns(OresSourceHttpHandleV1 exchange, int64_t* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_accept_ready_ns) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_accept_ready_ns(exchange, value_out);
    }
    return ores_source_http_actor_impl_exchange_accept_ready_ns(exchange, value_out);
}

extern "C" int32_t ores_source_http_exchange_set_route(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 operation, int64_t pipeline, int64_t contract) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_set_route) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_set_route(exchange, operation, pipeline, contract);
    }
    // This capability has no actor provider in the current native adapter.
    return ORES_HTTP_DENIED;
}

extern "C" int32_t ores_source_http_exchange_add_param(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1 value) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_add_param) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_add_param(exchange, name, value);
    }
    // This capability has no actor provider in the current native adapter.
    return ORES_HTTP_DENIED;
}

extern "C" int32_t ores_source_http_exchange_set_header(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 name, OresSourceStringHandleV1 value) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_set_header) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_set_header(exchange, name, value);
    }
    return ores_source_http_actor_impl_exchange_set_header(exchange, name, value);
}

extern "C" int32_t ores_source_http_exchange_respond(OresSourceHttpHandleV1 exchange, int64_t status, OresSourceStringHandleV1 content_type, OresSourceStringHandleV1 body, OresSourceHttpHandleV1* future_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_respond) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_respond(exchange, status, content_type, body, future_out);
    }
    return ores_source_http_actor_impl_exchange_respond(exchange, status, content_type, body, future_out);
}

extern "C" int32_t ores_source_http_exchange_body_text(OresSourceHttpHandleV1 exchange, OresSourceHttpHandleV1* future_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_body_text) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_body_text(exchange, future_out);
    }
    return ores_source_http_actor_impl_exchange_body_text(exchange, future_out);
}

extern "C" int32_t ores_source_http_exchange_start(OresSourceHttpHandleV1 exchange, int64_t status, OresSourceStringHandleV1 content_type, OresSourceHttpHandleV1* future_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_start) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_start(exchange, status, content_type, future_out);
    }
    return ores_source_http_actor_impl_exchange_start(exchange, status, content_type, future_out);
}

extern "C" int32_t ores_source_http_exchange_read_chunk(OresSourceHttpHandleV1 exchange, int64_t max_bytes, OresSourceHttpHandleV1* future_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_read_chunk) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_read_chunk(exchange, max_bytes, future_out);
    }
    return ores_source_http_actor_impl_exchange_read_chunk(exchange, max_bytes, future_out);
}

extern "C" int32_t ores_source_http_exchange_write_bytes(OresSourceHttpHandleV1 exchange, const uint8_t* bytes, uint64_t length, OresSourceHttpHandleV1* future_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_write_bytes) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_write_bytes(exchange, bytes, length, future_out);
    }
    return ores_source_http_actor_impl_exchange_write_bytes(exchange, bytes, length, future_out);
}

extern "C" int32_t ores_source_http_exchange_write_text(OresSourceHttpHandleV1 exchange, OresSourceStringHandleV1 text, OresSourceHttpHandleV1* future_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_write_text) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_write_text(exchange, text, future_out);
    }
    return ores_source_http_actor_impl_exchange_write_text(exchange, text, future_out);
}

extern "C" int32_t ores_source_http_exchange_finish(OresSourceHttpHandleV1 exchange, OresSourceHttpHandleV1* future_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_finish) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_finish(exchange, future_out);
    }
    return ores_source_http_actor_impl_exchange_finish(exchange, future_out);
}

extern "C" int32_t ores_source_http_exchange_abort(OresSourceHttpHandleV1 exchange) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_exchange_abort) return ORES_HTTP_DENIED;
        return ores_source_http_root_exchange_abort(exchange);
    }
    return ores_source_http_actor_impl_exchange_abort(exchange);
}

extern "C" int32_t ores_source_http_future_await(OresSourceHttpHandleV1 future, int64_t resume_pc) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_future_await) return ORES_HTTP_DENIED;
        return ores_source_http_root_future_await(future, resume_pc);
    }
    return ores_source_http_actor_impl_future_await(future, resume_pc);
}

extern "C" int32_t ores_source_http_future_take_void(OresSourceHttpHandleV1 future) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_future_take_void) return ORES_HTTP_DENIED;
        return ores_source_http_root_future_take_void(future);
    }
    return ores_source_http_actor_impl_future_take_void(future);
}

extern "C" int32_t ores_source_http_future_take_string(OresSourceHttpHandleV1 future, OresSourceStringHandleV1* value_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_future_take_string) return ORES_HTTP_DENIED;
        return ores_source_http_root_future_take_string(future, value_out);
    }
    return ores_source_http_actor_impl_future_take_string(future, value_out);
}

extern "C" int32_t ores_source_http_future_byte_count(OresSourceHttpHandleV1 future, uint64_t* count_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_future_byte_count) return ORES_HTTP_DENIED;
        return ores_source_http_root_future_byte_count(future, count_out);
    }
    return ores_source_http_actor_impl_future_byte_count(future, count_out);
}

extern "C" int32_t ores_source_http_future_take_bytes(OresSourceHttpHandleV1 future, uint8_t* destination, uint64_t capacity, uint64_t* count_out) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_future_take_bytes) return ORES_HTTP_DENIED;
        return ores_source_http_root_future_take_bytes(future, destination, capacity, count_out);
    }
    return ores_source_http_actor_impl_future_take_bytes(future, destination, capacity, count_out);
}

extern "C" int32_t ores_source_http_future_discard(OresSourceHttpHandleV1 future) {
    if (ores_source_http_root_is_current()) {
        if (!ores_source_http_root_future_discard) return ORES_HTTP_DENIED;
        return ores_source_http_root_future_discard(future);
    }
    return ores_source_http_actor_impl_future_discard(future);
}
