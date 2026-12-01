#ifndef ORESLANG_SOURCE_CHANNEL_TASK_H
#define ORESLANG_SOURCE_CHANNEL_TASK_H

#include <stdint.h>

enum {
    ORES_CHANNEL_TASK_ROOT = 0, ORES_CHANNEL_TASK_CHILD = 1,
    ORES_CHANNEL_TASK_FRAME_SLOTS = 16, ORES_CHANNEL_TASK_MAX_CAPACITY = 64
};

enum {
    ORES_CHANNEL_TASK_READ = 1, ORES_CHANNEL_TASK_WRITE, ORES_CHANNEL_TASK_JOIN
};

enum {
    ORES_CHANNEL_TASK_FAILED = 0, ORES_CHANNEL_TASK_PARKED, ORES_CHANNEL_TASK_DONE
};

/* Private compiler/runtime ABI. A step returns to the carrier after arming
 * a wait. Only the scheduler's matching WAKE may reenter it at next_pc. */
typedef int (*OresChannelTaskStep)(void* scope, uint32_t lane, uint32_t pc,
                                  int64_t* frame, int64_t input, int64_t* result);
int oreslang_channel_task_arm(void* scope, uint32_t lane, uint32_t next_pc,
                             uint32_t operation, int64_t value);
int oreslang_channel_task_run(int argc, char** argv, uint32_t capacity,
                             OresChannelTaskStep step);

#endif
