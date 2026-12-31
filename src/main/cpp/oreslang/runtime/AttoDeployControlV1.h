#pragma once
/*
 * Local control endpoint for `atto deploy` (one process, one host).
 *
 * Lets a separate controller process drive the cohorts of a running Atto
 * process over a Unix socket: inspect, stage, traffic, promote, abort, and
 * look up the receipt of an operation whose reply was lost. Every mutation goes
 * through atto_actor_cohort_operation_*_v1; this file adds no routing rules.
 * Wire format: docs/ATTO_DEPLOY_CONTROL_V1.md.
 *
 * The host drives it by calling poll; it owns no thread. All calls on one
 * endpoint must come from one thread at a time. That thread must not be an
 * actor carrier: staging reads and loads a file, and a slow client can hold a
 * poll for up to ATTO_DEPLOY_CONTROL_IO_MS.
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

/* Offer a cohort under a name ([A-Za-z0-9._-], 1 to 63 bytes). It must have no
 * candidate yet, and must outlive the last poll. BUSY: the name is taken. */
AttoDeployStatusV1 atto_deploy_control_add_cohort_v1(
    AttoDeployControlV1* control, const char* name, const char* actor_type, AttoActorCohortV1* cohort);

/* Wait up to timeout_ms for one connection and answer its one request, then
 * unload images that nothing uses any more. 1: a connection was handled.
 * 0: none came. -1: the socket failed. */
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
