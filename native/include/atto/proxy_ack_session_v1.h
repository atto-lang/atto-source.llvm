#ifndef ATTO_PROXY_ACK_SESSION_V1_H
#define ATTO_PROXY_ACK_SESSION_V1_H
#include "atto/proxy_ack_envelope_v1.h"
#define ATTO_PROXY_ACK_SLOTS_V1 64u
/* Serialized trusted host; caller-owned storage; no copying or live reinit.
 * Fresh session ID on reinit. Exclusive buffers and genuine I/O return/close
 * confirmation are caller obligations. Not an authenticated handshake or ABI. */
typedef struct {
    atto_proxy_ack_bounds_v1 bounds;
    uint64_t admitted, window;
    bool used;
} atto_proxy_ack_slot_v1;
typedef struct atto_proxy_ack_session_v1 {
    atto_proxy_ack_keys_v1 keys;
    atto_proxy_ack_slot_v1 slots[ATTO_PROXY_ACK_SLOTS_V1];
    uint64_t budget, debt, high;
    size_t limit, active;
    uint8_t role;
    bool poisoned, closed;
} atto_proxy_ack_session_v1;
typedef struct {
    const atto_proxy_ack_session_v1 *owner;
    uint8_t session[16];
    uint64_t incarnation, end;
    size_t slot;
} atto_proxy_ack_send_v1;
bool atto_proxy_ack_session_init_v1(atto_proxy_ack_session_v1 *, const atto_proxy_ack_keys_v1 *, uint8_t, size_t, uint64_t);
bool atto_proxy_ack_session_open_v1(atto_proxy_ack_session_v1 *, uint8_t, uint64_t, uint64_t, uint64_t, size_t *);
bool atto_proxy_ack_session_admit_v1(atto_proxy_ack_session_v1 *, size_t, uint64_t, atto_proxy_ack_send_v1 *);
bool atto_proxy_ack_session_finish_v1(atto_proxy_ack_session_v1 *, const atto_proxy_ack_send_v1 *, bool);
bool atto_proxy_ack_session_apply_v1(atto_proxy_ack_session_v1 *, size_t, const uint8_t *, size_t);
void atto_proxy_ack_session_poison_v1(atto_proxy_ack_session_v1 *);
bool atto_proxy_ack_session_confirm_close_v1(atto_proxy_ack_session_v1 *);
bool atto_proxy_ack_session_retire_v1(atto_proxy_ack_session_v1 *, size_t);
#endif
