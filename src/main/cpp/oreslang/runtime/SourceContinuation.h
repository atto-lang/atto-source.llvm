#ifndef ORESLANG_SOURCE_CONTINUATION_H
#define ORESLANG_SOURCE_CONTINUATION_H

#include <stdint.h>

enum {
    ORES_SOURCE_CONT_ROOT = 0, ORES_SOURCE_CONT_CHILD = 1,
    ORES_SOURCE_CONT_FRAME_SLOTS = 16,
    ORES_SOURCE_CONT_INPUT_DONE_SLOT = ORES_SOURCE_CONT_FRAME_SLOTS,
    ORES_SOURCE_CONT_MAX_CAPACITY = 64,
    ORES_SOURCE_CONT_MAX_STEPS = 128,
    ORES_SOURCE_CONT_QUANTUM_MIN = 128,
    ORES_SOURCE_CONT_QUANTUM_DEFAULT = 512,
    ORES_SOURCE_CONT_QUANTUM_MAX = 65536,
    /* Leave one credit for the executing WAKE and another for a wait. */
    ORES_SOURCE_CONT_MAX_CHANNEL_FUTURES = 6
};

enum {
    ORES_SOURCE_CONT_READ = 1, ORES_SOURCE_CONT_WRITE, ORES_SOURCE_CONT_JOIN,
    ORES_SOURCE_CONT_SLEEP, ORES_SOURCE_CONT_READABLE, ORES_SOURCE_CONT_COOPERATE,
    /* Slot 7 was the internal result-channel publication. */
    ORES_SOURCE_CONT_ITER_NEXT = 8, ORES_SOURCE_CONT_ITER_CLOSE, ORES_SOURCE_CONT_ITER_YIELD,
    ORES_SOURCE_CONT_ITER_PULL_SEND, ORES_SOURCE_CONT_ITER_CLOSE_SEND,
    ORES_SOURCE_CONT_ITER_PULL_READ, ORES_SOURCE_CONT_ITER_CLOSE_READ,
    ORES_SOURCE_CONT_ITER_DEMAND, ORES_SOURCE_CONT_CRITICAL
};

enum {
    ORES_SOURCE_CONT_CHANNELS = 1u, ORES_SOURCE_CONT_TIMERS = 2u,
    ORES_SOURCE_CONT_IO = 4u, ORES_SOURCE_CONT_TASKS = 8u,
    ORES_SOURCE_CONT_ITERATOR = 16u, ORES_SOURCE_CONT_CRITICAL_GATE = 32u,
    ORES_SOURCE_CONT_CHANNEL_FUTURES = 64u, ORES_SOURCE_CONT_SCALAR_JOIN = 128u,
    ORES_SOURCE_CONT_REDUCTIONS = 256u
};

enum {
    ORES_SOURCE_CONT_FAILED = 0, ORES_SOURCE_CONT_PARKED, ORES_SOURCE_CONT_DONE,
    ORES_SOURCE_CONT_ENTERED
};

/* Private compiler/runtime ABI. A step returns to the carrier after arming
 * a wait. The matching WAKE or TASK dispatch reenters it at next_pc. */
typedef int (*OresSourceContinuationStep)(void* scope, uint32_t lane, uint32_t pc,
                                  int64_t* frame, int64_t input, int64_t* result);
int oreslang_source_continuation_arm(void* scope, uint32_t lane, uint32_t next_pc,
                             uint32_t operation, int64_t value);
int oreslang_source_continuation_join(void* scope, uint32_t lane, uint32_t next_pc,
                                    int64_t* value);
int oreslang_source_continuation_channel(void* scope, uint32_t lane, uint32_t next_pc,
                                       uint32_t operation, int64_t input, int64_t* output);
int oreslang_source_continuation_leave_critical(void* scope, uint32_t lane);
int oreslang_source_continuation_begin_channel_future(void* scope, uint32_t lane,
    uint32_t id, uint32_t write, int64_t value);
int oreslang_source_continuation_await_channel_future(void* scope, uint32_t lane,
    uint32_t id, uint32_t next_pc, int64_t* value);
/* Private immutable scope configuration, read once per compiled dispatch. */
uint32_t oreslang_source_continuation_quantum(const void* scope);
int oreslang_source_continuation_run(int argc, char** argv, uint32_t capacity,
                                      uint32_t services, OresSourceContinuationStep step);

#endif
