#ifndef ATTO_PROXY_ACK_CREDIT_V1_H
#define ATTO_PROXY_ACK_CREDIT_V1_H
#include "atto/proxy_ack_envelope_v1.h"
/* One serialized trusted host owner, one stream, one in-flight send.
 * Caller must not copy, modify or reinitialize live state, must bind a fresh
 * session/incarnation, and must report completion only after I/O returns.
 * No socket, physical buffer ownership, aggregate quota or guest integration. */
typedef struct {
    atto_proxy_ack_keys_v1 keys;
    atto_proxy_ack_bounds_v1 bounds;
    uint64_t admitted, window;
    uint8_t local_role;
    bool live;
} atto_proxy_ack_credit_v1;
bool atto_proxy_ack_credit_init_v1(atto_proxy_ack_credit_v1 *g,
    const atto_proxy_ack_keys_v1 *keys, uint8_t role, uint8_t direction,
    uint64_t id, uint64_t incarnation, uint64_t window);
bool atto_proxy_ack_credit_admit_v1(atto_proxy_ack_credit_v1 *g, uint64_t n, uint64_t *end);
bool atto_proxy_ack_credit_finish_v1(atto_proxy_ack_credit_v1 *g, uint64_t end, bool success);
bool atto_proxy_ack_credit_apply_v1(atto_proxy_ack_credit_v1 *g, const uint8_t *frame, size_t n);
void atto_proxy_ack_credit_poison_v1(atto_proxy_ack_credit_v1 *g);
#endif
