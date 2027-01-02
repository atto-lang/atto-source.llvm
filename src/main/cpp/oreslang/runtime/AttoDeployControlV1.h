#pragma once
/*
 * Local control endpoint for `atto deploy` (one process, one host).
 *
 * Lets a separate controller process drive the cohorts of a running Atto
 * process over a Unix socket: inspect, stage, traffic, promote, abort, and
 * look up the receipt of an operation whose reply was lost. Every mutation goes
 * through an operation with a receipt; this file adds no routing rules.
 * Wire format: docs/ATTO_DEPLOY_CONTROL_V1.md.
 *
 * The host drives it by calling poll; it owns no thread. All calls on one
 * endpoint must come from one thread at a time. That thread must not be an
 * actor carrier: staging reads and loads a file, and a slow client can hold a
 * reply for up to ATTO_DEPLOY_CONTROL_IO_MS.
 *
 * Authority: the socket's directory must belong to this user with no group or
 * other access, and the connecting process must run as the same user. Anyone
 * who can run code as that user can deploy. Staged images need an expected
 * SHA-256. This is not a remote or multi-tenant API.
 */
#include "oreslang/runtime/AttoActorDeployV1.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ATTO_DEPLOY_CONTROL_MAX_COHORTS 64u
#define ATTO_DEPLOY_CONTROL_MAX_REQUEST 4096u
#define ATTO_DEPLOY_CONTROL_IO_MS 2000

typedef struct AttoDeployControlV1 AttoDeployControlV1;

/* Create the socket. A socket file left by a dead process is replaced; a live
 * one gives BUSY. INVALID_ARGUMENT: relative or too long path, or a directory
 * that other users can access. */
AttoDeployStatusV1 atto_deploy_control_open_v1(const char* socket_path, AttoDeployControlV1** out);

/* Create a socket that `atto-deploy --service NAME` finds, next to those of the
 * other processes of the service: DIR/NAME/PID.sock. DIR is $ATTO_DEPLOY_DIR, or
 * /tmp/atto-deploy-UID. Missing directories are made. Sockets that dead processes
 * of the service left behind are removed. NAME: a to z, 0 to 9, '.', '_' and '-',
 * starting with a letter or digit, at most 48 bytes. INVALID_ARGUMENT: another
 * name, or a directory that is not private to this user. BUSY: another process
 * held the directory's lock for too long. RESOURCE_LIMIT: the lock file or the
 * socket could not be made. */
AttoDeployStatusV1 atto_deploy_control_open_service_v1(const char* service, AttoDeployControlV1** out);

#ifndef ATTO_DEPLOY_CONTROL_TARGETS_ONLY /* a library without actor cohorts */
/* Offer a cohort under a name ([A-Za-z0-9._-], 1 to 63 bytes). It must have no
 * candidate yet, and must outlive the last poll. BUSY: the name is taken. */
AttoDeployStatusV1 atto_deploy_control_add_cohort_v1(
    AttoDeployControlV1* control, const char* name, const char* actor_type, AttoActorCohortV1* cohort);
#endif

/* How far the actors are with their change to the code that they should run. */
typedef struct AttoDeployDrainReportV1 {
    size_t draining;             /* actors that still finish work of the code before */
    uint64_t receives_cancelled; /* since the last stage, by actors that were late */
    uint64_t messages_lost;      /* the same: accepted, but only the code before could read them */
} AttoDeployDrainReportV1;

/* What came of running a new version on copies of live messages. Each comparison
 * counts once, under the first of these that holds. */
typedef struct AttoDeployComparisonV1 {
    uint64_t wanted;   /* how many receives to compare; over when all counts but left_out add up to it */
    uint64_t same;     /* the same state and messages, or both failed */
    uint64_t state;    /* the same messages, another state */
    uint64_t messages; /* other messages */
    uint64_t failed;   /* only the new version failed */
    uint64_t repaired; /* only the running version failed */
    uint64_t left_out; /* chosen, but it could not be compared, such as one that waits */
    const char* field; /* the field that differed first, or empty. Valid until the next call */
} AttoDeployComparisonV1;

/* Actors of another runtime. An entry means what the cohort function of the same
 * name means, and a runtime that cannot do something returns its error there.
 * An image pointer is the target's own handle: the endpoint only passes it on
 * and compares it. Entries are called on the thread that calls the endpoint. */
typedef struct AttoDeployTargetV1 {
    /* Like atto_actor_image_load_verified_v1; also gives the image's process-wide ID. */
    AttoDeployStatusV1 (*load)(void* target, const char* path, const uint8_t sha256[32],
                               const char* actor_type, AttoActorImageV1** image, uint64_t* id);
    AttoDeployStatusV1 (*retire)(void* target, AttoActorImageV1* image);
    uint64_t (*epoch)(void* target);
    AttoDeployStatusV1 (*health)(void* target, AttoDeployHealthReportV1* out);
    AttoDeployStatusV1 (*canary_tick)(void* target, uint64_t now, AttoCanaryReportV1* out);
    AttoDeployStatusV1 (*issue)(void* target, AttoDeployOperationIdV1* out);
    AttoDeployStatusV1 (*submit)(void* target, AttoDeployOperationIdV1 operation,
                                 const AttoDeployRequestV1* request, AttoDeployOperationReceiptV1* out);
    AttoDeployStatusV1 (*status)(void* target, AttoDeployOperationIdV1 operation, AttoDeployOperationReceiptV1* out);
    /* What the constructor of the stable version takes, for an operator who
     * chooses actors by an argument: "customer:String,number:int" in order, with
     * the type `int`, `String` or `other`, or "none". Empty: not known. Valid until
     * the next call. The entry itself may be NULL. */
    const char* (*arguments)(void* target);
    /* Why the last load or submit did not give OK, for a person: one line without
     * tabs, or empty. `status` and `submit` clear the reason of an earlier request.
     * Valid until the next call. The entry itself may be NULL. */
    const char* (*reason)(void* target);
    /* What `members` counts, such as "tenant". NULL: actors. */
    const char* member_kind;
    /* NULL: the members have no such drain. */
    void (*drain)(void* target, AttoDeployDrainReportV1* out);
    /* The digest that the compiler gave the code of this actor type in the stable
     * version, or in the candidate. NULL: not known. The entry itself may be NULL. */
    const uint8_t* (*code)(void* target, int candidate);
    /* The latest comparison of this candidate (ATTO_DEPLOY_OP_COMPARE). 0: there is
     * none. NULL: the members cannot do that. */
    int (*comparison)(void* target, AttoDeployComparisonV1* out);
    /* For members whose state outlives the process, else NULL. An earlier process
     * ended while it tried this image, and may have saved state that only this image
     * can take back. The members run none of it. `retire` is BUSY while they need it. */
    AttoDeployStatusV1 (*take_back)(void* target, AttoActorImageV1* image);
} AttoDeployTargetV1;

/* Like add_cohort_v1. An actor type may also contain dots here. The target must
 * outlive the endpoint. */
AttoDeployStatusV1 atto_deploy_control_add_target_v1(
    AttoDeployControlV1* control, const char* name, const char* actor_type,
    const AttoDeployTargetV1* operations, void* target);

/* The digest that the compiler gave the code outside the actors. `inspect` then
 * shows it as `main_code`. */
void atto_deploy_control_main_code_v1(AttoDeployControlV1* control, const uint8_t sha256[32]);

/* What "healthy" means for this cohort during an automatic canary, beyond
 * messages that fail: see AttoCanaryPolicyV1.healthy. It must be quick and must
 * not call the cohort. BUSY while a canary runs. */
AttoDeployStatusV1 atto_deploy_control_set_health_v1(
    AttoDeployControlV1* control, const char* name, AttoDeployHealthV1 healthy, void* context);

/* --- signed images (optional) ----------------------------------------------
 *
 * From now on `stage` needs a signature by one of the keys in this file, and so
 * does a stored image at the next start: see "Signed images" in atto-common-source
 * contracts/v1/hot-deploy/README.md. Call it first: INVALID_ARGUMENT once there is
 * a store or a cohort. INVALID_ARTIFACT: the file cannot be used. `*line` is
 * then the line at fault, or 0. The host must not go on without the check. */
#ifndef ATTO_DEPLOY_CONTROL_TARGETS_ONLY
AttoDeployStatusV1 atto_deploy_control_trust_v1(AttoDeployControlV1* control, const char* path, size_t* line);
/* Whether restore refuses the stored image of this cohort because no trusted key signed it. */
int atto_deploy_control_untrusted_v1(AttoDeployControlV1* control, const char* name);
#endif

/* --- surviving a restart (optional) ---------------------------------------
 *
 * With a store, each promoted image is copied into `directory` and recorded
 * there, and the next process starts its actors from it:
 *
 *   atto_deploy_control_use_store_v1(control, "/var/lib/shop/deploy", BUILD);
 *   atto_deploy_control_restore_v1(control, "pricing", "Pricing", &image);
 *   if (!image) image = built_in;           // nothing recorded, or not usable
 *   ... spawn with atto_actor_image_{init,handler}_v1(image), open the cohort
 *       with image, atto_deploy_control_add_cohort_v1(control, "pricing", ...)
 *   atto_deploy_control_started_v1(control);   // once the service is healthy
 *
 * Only the code survives. Actor state, receipts and unpromoted versions do not. */

/* A recorded image that was started this often without a started_v1 call is not
 * started again, so that a version that crashes on start cannot do so forever. */
#define ATTO_DEPLOY_CONTROL_START_ATTEMPTS 3u

/* Call before adding cohorts. The directory must be private to this user, like
 * the socket's. BUSY: another process uses it. `base_build` names the build of
 * this program ([A-Za-z0-9._-], 1 to 127 bytes), such as its commit. Records
 * made on another build are dropped: an ordinary release replaces deploys. */
AttoDeployStatusV1 atto_deploy_control_use_store_v1(
    AttoDeployControlV1* control, const char* directory, const char* base_build);

/* Load the image recorded for a cohort, checked against its recorded SHA-256.
 * OK with NULL: start the built-in version. Any other status also gives NULL:
 * the record or image is damaged, no trusted key signed the image, or the store
 * cannot be written; the host
 * decides whether to start the built-in version or stop. The endpoint owns the
 * image and keeps it loaded until close. */
#ifndef ATTO_DEPLOY_CONTROL_TARGETS_ONLY
AttoDeployStatusV1 atto_deploy_control_restore_v1(
    AttoDeployControlV1* control, const char* name, const char* actor_type, AttoActorImageV1** out);
#endif

/* The same for a target that is not added yet. */
AttoDeployStatusV1 atto_deploy_control_restore_target_v1(
    AttoDeployControlV1* control, const char* name, const char* actor_type,
    const AttoDeployTargetV1* operations, void* target, AttoActorImageV1** out);

/* After add_target_v1, for a target with `take_back`: load what an earlier process
 * tried and did not finish. OK if there was none. Any other status: one of them
 * cannot be used, and its record stays for a later start. */
AttoDeployStatusV1 atto_deploy_control_take_back_v1(AttoDeployControlV1* control, const char* name);

/* The process is healthy: restored images may be started again next time. */
AttoDeployStatusV1 atto_deploy_control_started_v1(AttoDeployControlV1* control);

/* Wait up to timeout_ms for one connection and answer its one request, then
 * unload images that nothing uses any more. Automatic canaries started through
 * the socket advance only during this call, so keep calling it. 1: a connection was handled.
 * 0: none came, or its request is not complete yet; the next call goes on with
 * it. -1: the socket failed. */
int atto_deploy_control_poll_v1(AttoDeployControlV1* control, int timeout_ms);

/* Images loaded through this endpoint that are still in memory. */
size_t atto_deploy_control_images_v1(const AttoDeployControlV1* control);

/* Remove the socket and free the endpoint. Close the cohorts and join their
 * actors first: an image still in use stays loaded for good and is counted in
 * the result. */
size_t atto_deploy_control_close_v1(AttoDeployControlV1* control);

#ifdef ATTO_DEPLOY_CONTROL_TESTING
/* Run the next `count` mutations but close the connection without replying. */
void atto_deploy_control_drop_replies_v1(AttoDeployControlV1* control, unsigned count);
#endif

#ifdef __cplusplus
}
#endif
