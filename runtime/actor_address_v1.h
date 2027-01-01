#ifndef ATTO_HOST_ACTOR_ADDRESS_V1_H
#define ATTO_HOST_ACTOR_ADDRESS_V1_H
#include <stdint.h>

/* Trusted host only. Authenticate scope, name, operation and protocol externally.
 * Tokens expire at process exit. One local runtime domain, nonzero tenant and
 * namespace. No pointers into the runtime are returned. Names are C strings.
 * 0 success, -1 invalid/stale/unavailable, -2 capacity/busy. */
#define ATTO_NAME_BYTES 128u
#define ATTO_ADDRESS_CAP 256u
typedef struct {
    uint64_t tenant, ns;
    char name[ATTO_NAME_BYTES + 1];
} AttoAddress;
typedef struct {
    AttoAddress address;
    uint64_t revision;
    uint32_t logical_slot; /* one-based, never reused in this profile */
} AttoBinding;

int atto_host_bind(const AttoAddress *, int32_t ref, AttoBinding *out);
int atto_host_resolve(const AttoAddress *, AttoBinding *out);
int atto_host_transfer_address(const AttoBinding *, int32_t replacement, AttoBinding *out);
int atto_host_unbind(const AttoBinding *);
int atto_host_send_address(const AttoBinding *, int64_t value);
/* Grant or revoke one sender incarnation's right to use a binding.
 * The callback receives only a scalar revision. Transfer revokes old grants. */
int atto_host_address_access(const AttoBinding *, int32_t sender, int allow);
int atto_actor_send_revision(uint64_t revision, int64_t value);
/* Trusted inspection of an entire namespace. Caller provides capacity entries.
 * Returns the count, or a negative status without partial output. */
int atto_host_addresses(uint64_t tenant, uint64_t ns, int32_t ref,
                        AttoBinding *out, uint32_t capacity);
/* Accept a reset at the next turn boundary. Fresh ref admits queued work
 * immediately. Success does not acknowledge completion of guest init. */
int atto_host_request_restart(uint64_t tenant, int32_t ref, int32_t *fresh);
#endif
