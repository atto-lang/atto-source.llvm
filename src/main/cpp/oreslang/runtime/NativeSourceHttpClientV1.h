#ifndef ORES_SOURCE_HTTP_CLIENT_V1_H
#define ORES_SOURCE_HTTP_CLIENT_V1_H
#include "NativeSourceHttpOperationsV1.h"
#ifdef __cplusplus
extern "C" {
#endif
/* All handle values are authenticated in the current source invocation.
 * Ordinary failures are typed code/message receipts. No raw host fd leaves
 * the client provider; the only writable span is compiler-owned byte staging. */
enum {
    ORES_HTTP_CLIENT_ERROR = 1,
    ORES_HTTP_CLIENT_PERMISSION = 2,
    ORES_HTTP_CLIENT_RESOURCE_LIMIT = 3,
    ORES_HTTP_CLIENT_TIMEOUT = 4,
    ORES_HTTP_CLIENT_INVALID_UTF8 = 5,
    ORES_HTTP_CLIENT_CONSUMED = 6
};
typedef struct {
    int64_t name, value;
} OresSourceHttpHeaderPairV1;
typedef int32_t (*OresSourceHttpInvocationRetireV1)(void *);
int32_t ores_source_http_actor_invocation_storage(uint64_t bytes, uint64_t alignment,
                                                  OresSourceHttpInvocationRetireV1 retire, void **out);
/* The same, but only the first `cleared` bytes are zero. The rest is undefined. */
int32_t ores_source_http_actor_invocation_storage_v2(uint64_t bytes, uint64_t cleared, uint64_t alignment,
                                                     OresSourceHttpInvocationRetireV1 retire, void **out);
int32_t ores_source_http_actor_byte_buffer(uint64_t count, uint8_t **out);
int32_t ores_source_http_client_configure_pool(int64_t origin, int64_t max_connections, int64_t max_waiters,
                                               int64_t idle_ms, int64_t max_age_ms, int64_t timeout_ms,
                                               int64_t *error_code, int64_t *error_message);
int32_t ores_source_http_client_request(int64_t method, int64_t url, const OresSourceHttpHeaderPairV1 *headers,
                                        uint64_t count, int64_t *future);
/* A stage returns READY/PARKED according to existing future_await. The
 * carrier provider advances the network operation across all readiness wakes
 * before the compiled continuation is entered. Query this terminal status
 * before consuming the result: READY=1, THROW=3, DENIED=0. */
int32_t ores_source_http_future_result_status(int64_t future);
int32_t ores_source_http_future_take_error(int64_t future, int64_t *code, int64_t *message);
int32_t ores_source_http_future_take_client_response(int64_t future, int64_t *response);
int32_t ores_source_http_client_response_status(int64_t response, int64_t *out);
int32_t ores_source_http_client_response_header_count(int64_t response, int64_t name, int64_t *out);
int32_t ores_source_http_client_response_header_at(int64_t response, int64_t name, int64_t index, int64_t *out);
int32_t ores_source_http_client_response_take_body(int64_t response, int64_t *body, int64_t *error_code,
                                                   int64_t *error_message);
int32_t ores_source_http_client_body_read_chunk(int64_t body, int64_t max_bytes, int64_t *future);
int32_t ores_source_http_client_body_close(int64_t body, int64_t *future);
int32_t ores_source_http_client_response_close(int64_t response, int64_t *future);
/* Existing future_byte_count / future_take_bytes and future_take_void
 * consume client read and close receipts respectively. */
int32_t ores_source_http_exchange_respond_bytes(int64_t exchange, int64_t status, int64_t content_type,
                                                const uint8_t *bytes, uint64_t length, int64_t *future);
/* Runtime data path. No body byte becomes a guest value on these four calls.
 * forward streams the unread request body of a borrowed exchange and resolves
 * like client_request. The other three write the whole client response: a
 * failure before the first byte leaves the exchange respondable, and a later
 * one cuts the client connection. Their future is taken with take_void. */
int32_t ores_source_http_client_forward(int64_t exchange, int64_t method, int64_t url,
                                        const OresSourceHttpHeaderPairV1 *headers, uint64_t count, int64_t max_body,
                                        int64_t *future);
int32_t ores_source_http_exchange_relay(int64_t exchange, int64_t status, int64_t content_type, int64_t body,
                                        int64_t max_bytes, int64_t *future);
int32_t ores_source_http_exchange_relay_response(int64_t exchange, int64_t response, int64_t max_bytes, int64_t *future);
int32_t ores_source_http_exchange_tunnel(int64_t exchange, int64_t authority, int64_t idle_ms, int64_t *future);
#ifdef __cplusplus
}
static_assert(sizeof(OresSourceHttpHeaderPairV1) == 16, "header pair ABI");
#else
_Static_assert(sizeof(OresSourceHttpHeaderPairV1) == 16, "header pair ABI");
#endif
#endif
