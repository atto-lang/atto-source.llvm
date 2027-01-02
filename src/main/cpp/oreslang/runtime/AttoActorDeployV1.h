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
 *   - one process; operation receipts are kept in memory only, and there is
 *     no distributed placement.
 * Descriptor digests are compatibility identifiers, not authority. The image
 * SHA-256 names the exact bytes that were loaded; it is not a signature check.
 */
#include "oreslang/runtime/SourceActorBootstrap.h"
#include "oreslang/runtime/AttoCanaryDecideV1.h"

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

/* One `upgrade from (...)` or `downgrade to (...)` block, compiled into the
 * image of the actor that declares it. Mirrors the compiler-emitted
 * `atto_actor_<Type>_migrations_v1` (optional symbol). `fields` holds two words
 * per field of the block's header: the FNV-1a-64 name id and the type tag.
 *   upgrade:   run(NULL, header order, own field order)
 *   downgrade: run(NULL, own field order, header order)
 * `run` is pure and returns nonzero if checked arithmetic fails. */
#define ATTO_ACTOR_MIGRATION_FIELDS_MAX 16u
typedef struct AttoActorMigrationV1 {
    uint64_t reverse;                /* 0 upgrade from, 1 downgrade to */
    uint64_t field_count;
    const uint64_t* fields;
    AttoActorStateMigrateV1 run;
} AttoActorMigrationV1;
typedef struct AttoActorMigrationsV1 {
    uint64_t count;
    const AttoActorMigrationV1* entries;
} AttoActorMigrationsV1;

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
    ATTO_DEPLOY_ROLLBACK_UNAVAILABLE = 9, /* no `downgrade to` for a schema change */
    ATTO_DEPLOY_NO_ELIGIBLE_ROUTE = 10, /* the assigned member may not take new messages */
    ATTO_DEPLOY_OPERATION_CONFLICT = 11, /* this operation ID belongs to a different request */
    ATTO_DEPLOY_RECEIPT_EXPIRED = 12,    /* too old to run; its receipt is gone */
    ATTO_DEPLOY_OUTCOME_UNKNOWN = 13     /* no record here: inspect the state, do not resend */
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

/* Load an independently compiled shared object, but only if its SHA-256 is
 * expected_sha256; otherwise INVALID_ARTIFACT, and none of its code has run.
 * Use a digest from an authenticated source, never one computed from `path`.
 *
 * The file is read once and a private copy of those bytes is loaded, so
 * replacing `path` at any time cannot change what runs. Resolves
 * `oreslang_actor_<type>_{init,on_message}` and `atto_actor_<type>_abi_v1`.
 * Constructors run during loading, and libraries it links to are not covered
 * by the digest. Trusted artifacts only: tenant code belongs in a tenant VM. */
AttoDeployStatusV1 atto_actor_image_load_verified_v1(
    const char* path, const uint8_t expected_sha256[32], const char* actor_type,
    AttoActorImageV1** out);

/* The same without an expected digest, for local development. */
AttoDeployStatusV1 atto_actor_image_load_v1(
    const char* path, const char* actor_type, AttoActorImageV1** out);

/* Attach the compiler's migration blocks to a static image, once, before it is
 * used in a cohort. Loaded images find theirs by symbol. */
AttoDeployStatusV1 atto_actor_image_static_migrations_v1(
    AttoActorImageV1* image, const AttoActorMigrationsV1* migrations);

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

/* The key of a text, such as a customer's name: the first 8 bytes of the
 * SHA-256 of its UTF-8 bytes, most significant first. An integer is its own key. */
uint64_t atto_deploy_text_key_v1(const char* text, size_t bytes);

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
    size_t restored;            /* RESTORE: go back to their state from before the upgrade */
    size_t carried;             /* RESTORE: have no such state, so their present one is carried back */
} AttoDeployRoutingReceiptV1;

/* Serialized controller routing change: CAS on expected_epoch, then publish a
 * new code route to every member whose bucket assignment changed. Members on
 * the candidate are exactly { m : bucket(salt, m.key) < candidate_bps }.
 * A crashed or stopped member is only reassigned (its restart uses the new
 * image); it never blocks the others. A failed increase is undone; after a
 * failed decrease, members already on stable stay there: retry it.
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

/* --- automatic canary controller -----------------------------------------
 *
 * Raises traffic through policy.steps_bps, needs min_samples successful turns
 * RUN BY THE CANDIDATE at each step, promotes after the last, and rolls back
 * on more than max_failures failures or a missed deadline. Rules and vectors:
 * atto-common-source stdlib/core/canary_control.atto. The host drives it by
 * calling tick with a nondecreasing time in any unit; it owns no thread or
 * clock. While RUNNING or ROLLING_BACK, manual routing calls return BUSY.
 * Volatile: a controller does not survive the process. */
#define ATTO_CANARY_MAX_STEPS 16u

typedef enum AttoCanaryPhaseV1 {
    ATTO_CANARY_IDLE = 0,
    ATTO_CANARY_RUNNING = 1,
    ATTO_CANARY_ROLLING_BACK = 2, /* rollback incomplete; the next tick retries */
    ATTO_CANARY_PROMOTED = 3,
    ATTO_CANARY_ROLLED_BACK = 4,  /* candidate dropped; retire it once leases drain */
    ATTO_CANARY_HALTED = 5        /* schema change cannot roll back: fenced, needs an operator */
} AttoCanaryPhaseV1;

typedef struct AttoCanaryPolicyV1 {
    uint32_t steps_bps[ATTO_CANARY_MAX_STEPS]; /* strictly increasing, last = 10000 */
    uint32_t step_count;
    uint64_t min_samples;       /* >= 1, per step */
    uint64_t max_ticks;         /* >= 1, per step; missing evidence rolls back */
    uint64_t max_failures;      /* tolerated over the whole rollout */
    AttoDeployHealthV1 healthy; /* optional; called with the cohort locked, so it
                                 * must be quick and must not call the cohort */
    void* context;
    int held;                   /* wait for canary_continue after each passed step, so that one
                                 * controller can move several processes together */
} AttoCanaryPolicyV1;

typedef struct AttoCanaryReportV1 {
    AttoCanaryPhaseV1 phase;
    uint32_t step;
    uint32_t candidate_bps;
    size_t on_candidate;
    uint64_t samples;           /* this step */
    uint64_t failures;          /* whole rollout */
    int fenced;
    uint64_t routing_epoch;
    int waiting;                /* held: the step has passed and can be released */
} AttoCanaryReportV1;

/* Requires a staged candidate with no traffic. A schema-changing candidate
 * accepts only the single step 10000. */
AttoDeployStatusV1 atto_actor_cohort_canary_start_v1(
    AttoActorCohortV1* cohort, const AttoCanaryPolicyV1* policy, uint64_t now,
    uint64_t expected_epoch, AttoCanaryReportV1* out);
AttoDeployStatusV1 atto_actor_cohort_canary_tick_v1(
    AttoActorCohortV1* cohort, uint64_t now, AttoCanaryReportV1* out);
/* Release a held canary that waits at the step with this routing epoch. The next
 * tick advances it, unless a failure came in between. NO_CANDIDATE: no canary
 * runs. STALE_EPOCH: another step. BUSY: it does not wait. */
AttoDeployStatusV1 atto_actor_cohort_canary_continue_v1(
    AttoActorCohortV1* cohort, uint64_t expected_epoch, AttoCanaryReportV1* out);
/* Operator stop: roll back now. */
AttoDeployStatusV1 atto_actor_cohort_canary_cancel_v1(
    AttoActorCohortV1* cohort, AttoCanaryReportV1* out);

/* Send to member `index`, rechecking eligibility for this message (atto-spec
 * #662 s8). NO_ELIGIBLE_ROUTE: the member is stopped, faulty on the candidate,
 * or the candidate is fenced; nothing is rerouted. BUSY: mailbox full or
 * closing. Messages sent with oreslang_source_actor_try_send_id bypass this. */
AttoDeployStatusV1 atto_actor_cohort_try_send_v1(
    AttoActorCohortV1* cohort, size_t index, int64_t payload, AttoDeployMemberV1* out);

/* --- operation receipts ---------------------------------------------------
 *
 * For a controller that may lose a reply: get an ID, submit the request under
 * it, and on doubt submit the identical request again. It runs at most once;
 * later submissions return the first receipt. Rules and vectors:
 * atto-common-source stdlib/core/deploy_receipt.atto. A refused operation is
 * recorded as well, so retrying after fixing the cause needs a new ID.
 *
 * An ID belongs to one cohort in one process. Receipts are not durable: IDs
 * from before a restart return OUTCOME_UNKNOWN. Calls made without an ID (the
 * functions above) leave no receipt. */
#define ATTO_DEPLOY_RECEIPT_CAPACITY 32u /* kept until this many later IDs are issued */

typedef struct AttoDeployOperationIdV1 {
    uint64_t namespace_id; /* random per cohort, never 0 */
    uint64_t sequence;     /* 1, 2, 3, ... */
} AttoDeployOperationIdV1;

typedef enum AttoDeployOperationKindV1 {
    ATTO_DEPLOY_OP_STAGE = 1,
    ATTO_DEPLOY_OP_SET_TRAFFIC = 2,
    ATTO_DEPLOY_OP_PROMOTE = 3,
    ATTO_DEPLOY_OP_ABORT = 4,
    ATTO_DEPLOY_OP_CANARY_START = 5,
    ATTO_DEPLOY_OP_CANARY_CANCEL = 6,
    ATTO_DEPLOY_OP_CANARY_CONTINUE = 7,
    ATTO_DEPLOY_OP_COMPARE = 8,
    ATTO_DEPLOY_OP_RESTORE = 9   /* back to the state from before the upgrade (atto-spec chapter 27, rule 23) */
} AttoDeployOperationKindV1;

/* What happens to an actor whose old receives or old mail do not end in time. */
typedef enum AttoDeployDrainPolicyV1 {
    ATTO_DEPLOY_DRAIN_DEFAULT = 0,   /* as the process was started */
    ATTO_DEPLOY_DRAIN_ROLL_BACK = 1, /* it keeps its old code */
    ATTO_DEPLOY_DRAIN_CANCEL = 2     /* it gives them up, and then changes */
} AttoDeployDrainPolicyV1;

/* Set the fields the kind uses; the others are ignored. */
typedef struct AttoDeployRequestV1 {
    AttoDeployOperationKindV1 kind;
    uint64_t expected_epoch;     /* all kinds except CANARY_CANCEL, which always applies */
    AttoActorImageV1* candidate; /* STAGE; not read when a receipt is replayed */
    uint64_t candidate_id;       /* STAGE: atto_actor_image_id_v1(candidate) */
    uint64_t key_argument;       /* STAGE: 0, or which constructor argument chooses the actors that run
                                  * the candidate, counted from 1. Cohorts refuse it: their host gives the keys */
    AttoDeployDrainPolicyV1 drain_policy; /* STAGE: for every move of this deploy, also back. Cohorts refuse
                                           * all but the default: they have no such drain */
    uint32_t candidate_bps;      /* SET_TRAFFIC */
    AttoCanaryPolicyV1 policy;   /* CANARY_START */
    uint64_t now;                /* CANARY_START */
    uint64_t compare_receives;   /* COMPARE: how many receives to compare, at least 1 */
    uint64_t compare_every;      /* COMPARE: one in how many, at least 1. Cohorts refuse this kind */
    uint64_t lose_changes;       /* RESTORE: so many changes since may each actor lose. Cohorts refuse this kind */
} AttoDeployRequestV1;

typedef struct AttoDeployOperationReceiptV1 {
    AttoDeployOperationIdV1 operation;
    AttoDeployOperationKindV1 kind;
    AttoDeployStatusV1 status;
    AttoDeployRoutingReceiptV1 routing; /* right after the operation ran */
    int replayed;                       /* 1 when nothing ran this time */
} AttoDeployOperationReceiptV1;

AttoDeployStatusV1 atto_actor_cohort_operation_issue_v1(
    AttoActorCohortV1* cohort, AttoDeployOperationIdV1* out);

/* Returns the operation's own status, first time and on replay. 11, 12, 13, or
 * INVALID_ARGUMENT for an ID never issued or an unknown kind, mean that nothing
 * ran and out->operation.sequence is 0. */
AttoDeployStatusV1 atto_actor_cohort_operation_submit_v1(
    AttoActorCohortV1* cohort, AttoDeployOperationIdV1 operation,
    const AttoDeployRequestV1* request, AttoDeployOperationReceiptV1* out);

/* Look a receipt up. OK: *out holds it. OUTCOME_UNKNOWN: no record of it (not
 * submitted yet, or issued by another cohort or process). */
AttoDeployStatusV1 atto_actor_cohort_operation_status_v1(
    AttoActorCohortV1* cohort, AttoDeployOperationIdV1 operation,
    AttoDeployOperationReceiptV1* out);

typedef enum AttoReceiptAdmitV1 {
    ATTO_RECEIPT_RUN = 0, ATTO_RECEIPT_REPLAY = 1, ATTO_RECEIPT_CONFLICT = 2,
    ATTO_RECEIPT_EXPIRED = 3, ATTO_RECEIPT_UNKNOWN = 4, ATTO_RECEIPT_INVALID = 5
} AttoReceiptAdmitV1;
AttoReceiptAdmitV1 atto_receipt_admit_v1(int same_namespace, int64_t sequence, int64_t issued,
                                         int64_t high, int retained, int same_request);
int64_t atto_receipt_issue_v1(int64_t issued);
int64_t atto_receipt_slot_v1(int64_t sequence, int64_t capacity);

/* The receipts of one deployment target, for a runtime that has its own idea of
 * a cohort. Not thread-safe; the cohort above keeps its own under its lock. */
typedef struct AttoDeployReceiptsV1 {
    uint64_t namespace_id;
    int64_t issued, high;         /* last sequence issued; highest ever run */
    struct {
        AttoDeployRequestV1 request;
        AttoDeployOperationReceiptV1 receipt; /* sequence 0 = empty slot */
    } kept[ATTO_DEPLOY_RECEIPT_CAPACITY];
} AttoDeployReceiptsV1;
/* Runs a request and fills in the routing that results from it. */
typedef AttoDeployStatusV1 (*AttoDeployRunV1)(
    void* target, const AttoDeployRequestV1* request, AttoDeployRoutingReceiptV1* routing);
AttoDeployStatusV1 atto_deploy_receipts_open_v1(AttoDeployReceiptsV1* receipts);
AttoDeployStatusV1 atto_deploy_receipts_issue_v1(AttoDeployReceiptsV1* receipts, AttoDeployOperationIdV1* out);
AttoDeployStatusV1 atto_deploy_receipts_submit_v1(
    AttoDeployReceiptsV1* receipts, AttoDeployOperationIdV1 operation, const AttoDeployRequestV1* request,
    AttoDeployRunV1 run, void* target, AttoDeployOperationReceiptV1* out);
AttoDeployStatusV1 atto_deploy_receipts_status_v1(
    const AttoDeployReceiptsV1* receipts, AttoDeployOperationIdV1 operation, AttoDeployOperationReceiptV1* out);

/* Releases cohort references on its images (not the actors). */
void atto_actor_cohort_close_v1(AttoActorCohortV1* cohort);

#ifdef __cplusplus
}
#endif
