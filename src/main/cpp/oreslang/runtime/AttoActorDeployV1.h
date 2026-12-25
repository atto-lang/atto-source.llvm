#pragma once
/*
 * Atto actor deployment v1 — native (LLVM AOT) same-process hot deploy.
 *
 * Trusted host / deployment-controller API. Implements, for the native source
 * actor runtime, the portable operations of the Atto deployment contract
 * (atto-spec architecture/actor-deployment-api-v1.md): stage an independently
 * compiled actor image, route a deterministic keyed cohort to it by integer
 * basis points with a routing-epoch CAS (100 bps = 1%), observe health, roll
 * traffic back, and retire an image only once no actor holds a lease on it.
 * No OS process is started or stopped; actor IDs, mailboxes and actor-owned
 * heaps are unchanged by every operation here.
 *
 * v1 scope (fail closed outside it):
 *   - DATA protocol and parent CONTROL contract identities must match.
 *   - same state schema: code-only swap on the same heap.
 *   - changed state schema: only a DERIVED migration (atto-spec #662 s3,
 *     #684): fields with the same name and type are carried, newly added
 *     fields take their compile-time constant initializer. Removed, renamed
 *     or retyped fields, or a new field without a constant initializer,
 *     need an explicit migrator and return ATTO_DEPLOY_INCOMPATIBLE. With no
 *     reverse migrator, a migrating candidate is promote-all or abort-before-
 *     routing: partial traffic and moving migrated members back return
 *     ATTO_DEPLOY_ROLLBACK_UNAVAILABLE (#662 s5).
 *   - synchronous scalar receivers; the suspending Task<int> profile is
 *     refused.
 *   - one process; no durable receipts or distributed placement.
 * Descriptor digests are compatibility identifiers, not authority. The image
 * SHA-256 is provenance for audit, not a signature check.
 */
#include "oreslang/runtime/SourceActorBootstrap.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ATTO_ACTOR_CODE_ABI_MAGIC UINT64_C(0x3154434F4F545441) /* "ATTOACT1" */
#define ATTO_ACTOR_CODE_ABI_VERSION UINT64_C(1)
#define ATTO_ACTOR_CODE_FLAG_TASK_PROFILE UINT64_C(1)
#define ATTO_DEPLOY_BPS_TOTAL 10000u

/* Mirrors the compiler-emitted `atto_actor_<Type>_abi_v1` constant
 * (backend/AttoActorCodeImageV1.hpp). */
typedef struct AttoActorCodeAbiV1 {
    uint64_t magic;
    uint64_t abi_version;
    uint64_t field_count;
    uint64_t state_schema_id;
    uint64_t protocol_id;
    uint64_t flags;
    uint64_t supervisor_protocol_id; /* CONTROL contract with the parent supervisor */
    uint64_t slot_capacity;          /* heap slots: fields + handler-owned temporaries */
} AttoActorCodeAbiV1;

typedef enum AttoDeployStatusV1 {
    ATTO_DEPLOY_OK = 0,
    ATTO_DEPLOY_INVALID_ARTIFACT = 1,  /* unreadable, missing symbols, bad descriptor */
    ATTO_DEPLOY_INCOMPATIBLE = 2,      /* schema / protocol / field count / profile */
    ATTO_DEPLOY_STALE_EPOCH = 3,
    ATTO_DEPLOY_BUSY = 4,              /* image still leased by actors */
    ATTO_DEPLOY_NO_CANDIDATE = 5,
    ATTO_DEPLOY_BAD_MEMBER = 6,        /* actor unknown, stopping, or generation drift */
    ATTO_DEPLOY_INVALID_ARGUMENT = 7,
    ATTO_DEPLOY_RESOURCE_LIMIT = 8,
    ATTO_DEPLOY_ROLLBACK_UNAVAILABLE = 9 /* no reverse migrator for a schema change */
} AttoDeployStatusV1;

typedef struct AttoActorImageV1 AttoActorImageV1;
typedef struct AttoActorCohortV1 AttoActorCohortV1;

/* --- images ------------------------------------------------------------ */

/* The image statically linked into the host (no loader, never unloaded).
 * fields_table: the compiler-emitted `atto_actor_<type>_fields_v1` words, or
 * NULL (the image then cannot take part in a schema migration). */
AttoDeployStatusV1 atto_actor_image_static_v1(
    const char* actor_type, const AttoActorCodeAbiV1* abi, const uint64_t* fields_table,
    OresSourceActorInit init, OresSourceActorMessage on_message,
    AttoActorImageV1** out);

/* dlopen(RTLD_NOW|RTLD_LOCAL) an independently compiled shared object and
 * resolve `oreslang_actor_<type>_{init,on_message}` and `atto_actor_<type>_abi_v1`
 * from the loader lookup scope. Native constructors and dependency code may run
 * during dlopen. Trusted immutable artifacts only; the path digest is not a
 * signature or a binding to the exact mapped bytes. */
AttoDeployStatusV1 atto_actor_image_load_v1(
    const char* path, const char* actor_type, AttoActorImageV1** out);

const AttoActorCodeAbiV1* atto_actor_image_abi_v1(const AttoActorImageV1* image);
/* 32 bytes; all zero for a static image. */
const uint8_t* atto_actor_image_sha256_v1(const AttoActorImageV1* image);
uint64_t atto_actor_image_id_v1(const AttoActorImageV1* image); /* process-monotonic */
uint64_t atto_actor_image_leases_v1(const AttoActorImageV1* image);
OresSourceActorInit atto_actor_image_init_v1(const AttoActorImageV1* image);
OresSourceActorMessage atto_actor_image_handler_v1(const AttoActorImageV1* image);

/* Unload and free. ATTO_DEPLOY_BUSY while any actor (adopted or pending
 * route) still leases the image or a cohort still references it. */
AttoDeployStatusV1 atto_actor_image_retire_v1(AttoActorImageV1* image);

/* --- deterministic keyed routing ---------------------------------------- */

/* Portable bucket function, identical on every Atto backend:
 *   splitmix64(key XOR salt) mod 10000.
 * Shared vectors: tests/fixtures/atto-hot-deploy/bucket-vectors-v1.txt. */
uint32_t atto_deploy_bucket_v1(uint64_t salt, uint64_t affinity_key);

/* --- cohorts ------------------------------------------------------------ */

AttoDeployStatusV1 atto_actor_cohort_open_v1(
    AttoActorImageV1* stable, uint64_t salt, size_t capacity,
    AttoActorCohortV1** out);

/* Register an actor that was spawned with the stable image's init/handler
 * and has never been republished (code generation 1). */
AttoDeployStatusV1 atto_actor_cohort_add_v1(
    AttoActorCohortV1* cohort, OresSourceActorId actor, uint64_t affinity_key);

/* Verify candidate compatibility against the stable image; no routing change. */
AttoDeployStatusV1 atto_actor_cohort_stage_v1(
    AttoActorCohortV1* cohort, AttoActorImageV1* candidate);

typedef struct AttoDeployRoutingReceiptV1 {
    uint64_t routing_epoch;     /* new epoch (unchanged on failure) */
    uint32_t candidate_bps;
    size_t members;
    size_t on_candidate;
    size_t moved_to_candidate;
    size_t moved_to_stable;
} AttoDeployRoutingReceiptV1;

/* Serialized controller routing change: CAS on expected_epoch, then publish a
 * new code route to every member whose bucket assignment changed. Members on
 * the candidate are exactly { m : bucket(salt, m.key) < candidate_bps }.
 * 0 = full traffic rollback, 10000 = full rollout. Member publication is
 * sequential; partial visibility and failed compensation are not atomic.
 * Production use requires a stronger transaction and failure fencing. */
AttoDeployStatusV1 atto_actor_cohort_set_traffic_v1(
    AttoActorCohortV1* cohort, uint32_t candidate_bps, uint64_t expected_epoch,
    AttoDeployRoutingReceiptV1* out);

/* After a full rollout: the candidate becomes the stable image and the
 * cohort has no candidate. Requires candidate_bps == 10000. */
AttoDeployStatusV1 atto_actor_cohort_promote_v1(
    AttoActorCohortV1* cohort, uint64_t expected_epoch, uint64_t* out_epoch);

/* Drop the candidate (requires candidate_bps == 0). The caller may then
 * retire it once its leases drain. */
AttoDeployStatusV1 atto_actor_cohort_abort_v1(
    AttoActorCohortV1* cohort, uint64_t expected_epoch, uint64_t* out_epoch);

typedef int (*AttoDeployHealthV1)(OresSourceActorId actor,
                                  const OresSourceActorMessageReceipt* receipt,
                                  void* ctx);

typedef struct AttoDeployHealthReportV1 {
    size_t candidate_members;
    size_t candidate_unhealthy;
    size_t stable_members;
    size_t stable_unhealthy;
} AttoDeployHealthReportV1;

/* Evaluate every member: unhealthy if its failed-message count grew since it
 * was last routed, or `predicate` (optional) returns 0. */
AttoDeployStatusV1 atto_actor_cohort_health_v1(
    AttoActorCohortV1* cohort, AttoDeployHealthV1 predicate, void* ctx,
    AttoDeployHealthReportV1* out);

typedef struct AttoDeployMemberV1 {
    OresSourceActorId actor;
    uint64_t affinity_key;
    uint32_t bucket;
    int on_candidate;
    uint64_t code_generation;   /* latest published for this member */
} AttoDeployMemberV1;

size_t atto_actor_cohort_size_v1(const AttoActorCohortV1* cohort);
AttoDeployStatusV1 atto_actor_cohort_member_v1(
    AttoActorCohortV1* cohort, size_t index, AttoDeployMemberV1* out);
uint64_t atto_actor_cohort_epoch_v1(AttoActorCohortV1* cohort);

/* --- supervisor / actor seam --------------------------------------------
 *
 * A code swap (set_traffic, rollback) keeps the incarnation, so the parent
 * supervisor's link, CONTROL lane and terminal notices are untouched: there
 * is nothing to reconnect. The seam that does move is RESTART. When a member
 * fails and its supervisor restarts it, the replacement incarnation must run
 * the image currently ROUTED for that member's key — the candidate while the
 * key is in the canary, the stable image otherwise or after rollback — never
 * whatever image the host happened to link. This call is that restart: under
 * the cohort lock (so routing cannot change in between) it spawns a fresh
 * incarnation from the routed image, holding a lease on it for the new
 * incarnation's lifetime, and rebinds the member to it. Subsequent
 * set_traffic/rollback calls then reconnect the NEW incarnation to whichever
 * image routing selects. State is not carried over: restart means a new
 * incarnation (fresh heap), as in the deployment contract.
 *
 * Precondition: the failed incarnation has been stopped and joined by its
 * supervisor (ATTO_DEPLOY_BUSY otherwise). */
typedef struct AttoDeployRestartV1 {
    OresSourceActorId failed;
    OresSourceActorId replacement;
    uint64_t image_id;
    int on_candidate;
    uint64_t routing_epoch;
} AttoDeployRestartV1;

AttoDeployStatusV1 atto_actor_cohort_restart_member_v1(
    AttoActorCohortV1* cohort, OresSourceActorId failed, AttoDeployRestartV1* out);

/* Per-actor staged-byte reservation for schema migrations (#662 s3; atto-cbc21
 * HU14). Each migrating adoption is refused with heap status NO_MEMORY before
 * any allocation if it would stage more; the member keeps its old heap and
 * route and reports unhealthy. Default: unlimited. 0 is invalid. */
AttoDeployStatusV1 atto_actor_cohort_set_migration_budget_v1(AttoActorCohortV1* cohort, uint64_t bytes);

/* atto-cbc21 old-heap digest v1:
 *   SHA-256("atto-cbc21-heap-digest:v1\0" || u64le(schema_fingerprint) ||
 *           u32le(field_count) || i64le(field[i]) for i in slot order)
 * schema_fingerprint is the descriptor state_schema_id. */
void atto_deploy_heap_digest_v1(uint64_t schema_fingerprint, const int64_t* fields,
                                uint32_t field_count, uint8_t out[32]);

/* Releases cohort references on its images (not the actors). */
void atto_actor_cohort_close_v1(AttoActorCohortV1* cohort);

#ifdef __cplusplus
}
#endif
