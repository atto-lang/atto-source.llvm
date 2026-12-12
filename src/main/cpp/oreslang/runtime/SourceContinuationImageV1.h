#ifndef ORESLANG_SOURCE_CONTINUATION_IMAGE_V1_H
#define ORESLANG_SOURCE_CONTINUATION_IMAGE_V1_H
#include "oreslang/runtime/SourceContinuation.h"

/* Trusted host entry point for one immutable executable scope. The caller
 * must already own a pin on the image providing step and transfer that pin
 * here. The caller, release callback and runtime must reside outside that
 * image; no guest pointer may escape. Once release is non-null, this call
 * consumes the pin on EVERY normal return, including admission failure.
 * A null release is rejected without consuming anything.
 *
 * SourceContinuation.run drains and destroys its scheduler before returning.
 * Retain the pin over all activations, pending waits, READY dispatch, failure
 * and physical shutdown. This deliberately pins a whole scope, not an actor
 * route; it does not enable suspending actor deployment or cross-image resume.
 * Nonlocal unwind and forced thread termination remain unsupported. */
typedef void (*OresSourceContinuationReleaseV1)(void* pin);
static inline int oreslang_source_continuation_run_leased_v1(
        int argc, char** argv, uint32_t capacity, uint32_t services,
        OresSourceContinuationStep step, void* pin,
        OresSourceContinuationReleaseV1 release) {
    if (!release) return 125;
    const int status = oreslang_source_continuation_run(argc, argv, capacity, services, step);
    release(pin);
    return status;
}
#endif
