#ifndef ATTO_PROXY_ACK_ENVELOPE_V1_H
#define ATTO_PROXY_ACK_ENVELOPE_V1_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define ATTO_PROXY_ACK_SIZE_V1 81u
/* Trusted host reference only. A credit ACK is NOT a delivery receipt.
 * Caller binds live session/route, owns inputs exclusively, and serializes
 * verification with credit mutation. Keys originate from authenticated setup.
 * On rejection, *offset is unchanged. No socket or guest capability. */
typedef struct {
    uint8_t session[16], initiator_key[32], responder_key[32];
} atto_proxy_ack_keys_v1;
typedef struct {
    uint8_t direction;
    uint64_t id, incarnation, completed, acknowledged;
} atto_proxy_ack_bounds_v1;
bool atto_proxy_ack_verify_v1(const uint8_t *frame, size_t length,
    const atto_proxy_ack_keys_v1 *keys, uint8_t local_role,
    const atto_proxy_ack_bounds_v1 *bounds, uint64_t *offset);
#endif
