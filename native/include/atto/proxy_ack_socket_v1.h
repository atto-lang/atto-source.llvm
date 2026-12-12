#ifndef ATTO_PROXY_ACK_SOCKET_V1_H
#define ATTO_PROXY_ACK_SOCKET_V1_H
#include "atto/proxy_ack_session_v1.h"
#include <pthread.h>
/* Linux blocking stream socket, exclusive fd ownership after successful init.
 * Trusted host only; no copying/reinit, no concurrent destroy. Caller owns
 * input/output buffers through return and configures socket timeouts.
 * No positive SO_LINGER, external fd access, or pthread cancellation of calls. */
#define ATTO_PROXY_FRAME_MAX_V1 1048576u
typedef enum { ATTO_SOCKET_OK, ATTO_SOCKET_BUSY, ATTO_SOCKET_REJECTED, ATTO_SOCKET_IO } atto_socket_result_v1;
typedef struct {
    pthread_mutex_t lock;
    atto_proxy_ack_session_v1 gate;
    int fd;
    bool reading, shutdown_attempted, close_failed;
} atto_proxy_ack_socket_v1;
typedef struct { uint64_t debt; bool poisoned, reading, writing, closed, close_failed; } atto_proxy_ack_snapshot_v1;
bool atto_proxy_ack_socket_init_v1(atto_proxy_ack_socket_v1 *, int, const atto_proxy_ack_keys_v1 *, uint8_t, size_t, uint64_t);
bool atto_proxy_ack_socket_open_v1(atto_proxy_ack_socket_v1 *, uint8_t, uint64_t, uint64_t, uint64_t, size_t *);
atto_socket_result_v1 atto_proxy_ack_socket_send_v1(atto_proxy_ack_socket_v1 *, size_t, const uint8_t *, size_t);
atto_socket_result_v1 atto_proxy_ack_socket_read_v1(atto_proxy_ack_socket_v1 *, uint8_t *, size_t, size_t *);
/* Absolute CLOCK_MONOTONIC nanoseconds, nonzero. Expired before admission
 * rejects without mutation; expiry after admission poisons the session.
 * No hard real-time guarantee (mutex and syscall scheduling). */
bool atto_proxy_ack_socket_now_v1(uint64_t *);
atto_socket_result_v1 atto_proxy_ack_socket_send_until_v1(atto_proxy_ack_socket_v1 *, size_t, const uint8_t *, size_t, uint64_t);
atto_socket_result_v1 atto_proxy_ack_socket_read_until_v1(atto_proxy_ack_socket_v1 *, uint8_t *, size_t, size_t *, uint64_t);
bool atto_proxy_ack_socket_apply_v1(atto_proxy_ack_socket_v1 *, size_t, const uint8_t *, size_t);
/* Stop admission and request shutdown. True only after successful close;
 * false can mean draining or terminal close failure. Never retries close. */
bool atto_proxy_ack_socket_stop_v1(atto_proxy_ack_socket_v1 *);
bool atto_proxy_ack_socket_retire_v1(atto_proxy_ack_socket_v1 *, size_t);
atto_proxy_ack_snapshot_v1 atto_proxy_ack_socket_snapshot_v1(atto_proxy_ack_socket_v1 *);
/* All callers must have joined; successful close required. */
bool atto_proxy_ack_socket_destroy_v1(atto_proxy_ack_socket_v1 *);
#endif
