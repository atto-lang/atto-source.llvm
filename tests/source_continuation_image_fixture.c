#include "oreslang/runtime/SourceContinuation.h"
/* Host-resident check; the image cannot run after the host releases its pin. */
extern int atto_test_lease_live(void);
int atto_test_step(void* scope, uint32_t lane, uint32_t pc,
                   int64_t* frame, int64_t input, int64_t* result) {
    (void)input;
    if (!atto_test_lease_live() || lane != ORES_SOURCE_CONT_ROOT)
        return ORES_SOURCE_CONT_FAILED;
    if (pc == 0) {
        frame[0] = 41;
        return oreslang_source_continuation_arm(scope,lane,1,ORES_SOURCE_CONT_SLEEP,1000000);
    }
    if (pc != 1 || frame[0] != 41) return ORES_SOURCE_CONT_FAILED;
    *result = frame[0] + 1;
    return ORES_SOURCE_CONT_DONE;
}
int atto_test_failure(void* scope, uint32_t lane, uint32_t pc,
                      int64_t* frame, int64_t input, int64_t* result) {
    (void)scope; (void)lane; (void)pc; (void)frame; (void)input; (void)result;
    if (!atto_test_lease_live()) return ORES_SOURCE_CONT_DONE;
    return ORES_SOURCE_CONT_FAILED;
}
