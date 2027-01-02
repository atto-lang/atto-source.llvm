#ifndef ATTO_CANARY_DECIDE_V1_H
#define ATTO_CANARY_DECIDE_V1_H
#include <stdint.h>
/* What an automatic canary does next. Mirrors canary_decide and canary_held_decide in
 * atto-common-source stdlib/core/canary_control.atto. Both actor runtimes use
 * this function, and scripts/test-atto-actor-hot-deploy-v1.sh checks it against
 * contracts/v1/hot-deploy/canary-vectors-v1.txt and canary-held-vectors-v1.txt. */
typedef enum AttoCanaryActionV1 {
    ATTO_CANARY_HOLD = 0, ATTO_CANARY_ADVANCE = 1, ATTO_CANARY_ROLLBACK = 2
} AttoCanaryActionV1;

static inline AttoCanaryActionV1 atto_canary_decide_v1(int64_t members, int64_t failures, int64_t max_failures,
                                                       int64_t samples, int64_t min_samples,
                                                       int64_t elapsed, int64_t max_elapsed) {
    if (members < 0 || failures < 0 || max_failures < 0 || samples < 0
        || min_samples < 1 || elapsed < 0 || max_elapsed < 1 || failures > max_failures)
        return ATTO_CANARY_ROLLBACK;
    if (members == 0 || samples >= min_samples) return ATTO_CANARY_ADVANCE;
    return elapsed >= max_elapsed ? ATTO_CANARY_ROLLBACK : ATTO_CANARY_HOLD;
}

/* A held canary waits after each passed step until its controller releases it.
 * The deadline of the step also ends the wait, so a controller that is gone
 * leaves nothing half rolled out. */
static inline AttoCanaryActionV1 atto_canary_held_decide_v1(AttoCanaryActionV1 action, int released,
                                                            int64_t elapsed, int64_t max_elapsed) {
    if (action != ATTO_CANARY_ADVANCE || released) return action;
    return elapsed >= max_elapsed ? ATTO_CANARY_ROLLBACK : ATTO_CANARY_HOLD;
}
#endif
