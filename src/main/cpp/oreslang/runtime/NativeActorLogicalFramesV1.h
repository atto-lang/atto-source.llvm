#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct OresNativeActorLogicalFramesV1 OresNativeActorLogicalFramesV1;
typedef struct {
    uint64_t owner, incarnation, domain;
    uint32_t slot;
    uint64_t generation;
} OresLogicalTurnV1;
typedef struct {
    OresLogicalTurnV1 turn;
    uint32_t depth;
    uint64_t generation;
} OresLogicalFrameV1;

/* One aggregate obligation per kind per frame; trusted host only.
 * The caller must aggregate multiple underlying loans/cleanup records and
 * settle all of them before releasing this ticket. No raw pointer is exposed.
 * The current bound carrier alone may acquire or settle an obligation. */
typedef enum {
    ORES_LOGICAL_FRAME_PIN_V1 = 1,
    ORES_LOGICAL_FRAME_CLEANUP_V1 = 2
} OresLogicalFrameObligationKindV1;
typedef struct {
    OresLogicalFrameV1 frame;
    uint64_t ticket;
    uint32_t kind;
} OresLogicalFrameObligationV1;

/* Trusted host/AOT ABI, not a guest-visible raw-pointer capability.
 * All storage is allocated at startup and reclaimed deterministically.
 * A regular actor can have multiple simultaneous physical receiver turns;
 * serial actors must be configured with max_turns = 1.
 * max_turns <= 64, max_depth <= 256, frame_bytes <= 1024, total <= 16 MiB.
 */
OresNativeActorLogicalFramesV1* ores_logical_frames_v1_open(
    uint64_t owner, uint64_t incarnation, uint32_t max_turns,
    uint32_t max_depth, uint32_t frame_bytes);
int ores_logical_frames_v1_begin(OresNativeActorLogicalFramesV1*,
    uint64_t owner, uint64_t incarnation, OresLogicalTurnV1* out);
/* Parking removes physical frame access while retaining the logical turn.
 * Only a trusted scheduler callback may claim it after authenticating the
 * exact retained receive. This ABI is never exposed to guest code. */
int ores_logical_frames_v1_park(OresNativeActorLogicalFramesV1*, OresLogicalTurnV1);
int ores_logical_frames_v1_claim_parked(OresNativeActorLogicalFramesV1*, OresLogicalTurnV1);
int ores_logical_frames_v1_push(OresNativeActorLogicalFramesV1*,
    OresLogicalTurnV1, OresLogicalFrameV1* out);
int ores_logical_frames_v1_read(OresNativeActorLogicalFramesV1*,
    OresLogicalFrameV1, uint32_t offset, void* out, uint32_t bytes);
int ores_logical_frames_v1_write(OresNativeActorLogicalFramesV1*,
    OresLogicalFrameV1, uint32_t offset, const void* data, uint32_t bytes);
/* An exact ticket is one-shot, survives park/claim, and cannot be reused.
 * Failure leaves the output and frame unchanged. Settlement is the caller's
 * assertion that the aggregate obligation is finished, not a destructor. */
int ores_logical_frames_v1_retain(OresNativeActorLogicalFramesV1*,
    OresLogicalFrameV1, OresLogicalFrameObligationKindV1,
    OresLogicalFrameObligationV1* out);
int ores_logical_frames_v1_release(OresNativeActorLogicalFramesV1*,
    OresLogicalFrameObligationV1);
/* Pop and cancel reject outstanding obligations without scrubbing anything. */
int ores_logical_frames_v1_pop(OresNativeActorLogicalFramesV1*,
    OresLogicalFrameV1);
/* Normal exit requires depth==0. Cancel scrubs the turn only when no frame
 * has an outstanding retention obligation; caller must settle cleanup/loans
 * first. Success invalidates frame/turn tokens, including after quota failure. */
int ores_logical_frames_v1_end(OresNativeActorLogicalFramesV1*,
    OresLogicalTurnV1);
int ores_logical_frames_v1_cancel(OresNativeActorLogicalFramesV1*,
    OresLogicalTurnV1);
/* Close rejects outstanding turns; never free a buffer in use by another
 * carrier. After a successful close the pointer must not be reused. */
int ores_logical_frames_v1_close(OresNativeActorLogicalFramesV1*);
#ifdef __cplusplus
}
#endif
