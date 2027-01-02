#ifndef ORES_NATIVE_SOURCE_MIXED_SELECT_V2_H
#define ORES_NATIVE_SOURCE_MIXED_SELECT_V2_H
#include "NativeSourceRecursiveTransferV2.h"
#ifdef __cplusplus
extern "C" {
#endif
enum {
    ORES_SOURCE_SELECT_STREAM = 1, ORES_SOURCE_SELECT_CHANNEL = 2, ORES_SOURCE_SELECT_TASK = 3,
    ORES_SOURCE_SELECT_VALUE = 1, ORES_SOURCE_SELECT_ERROR = 2, ORES_SOURCE_SELECT_EOF = 3,
    ORES_SOURCE_SELECT_RAISED = 4 /* a TASK raised its error */
};
typedef struct { int64_t kind, capability; } OresSourceSelectArmV2;
/* Winner ordinal and kind identify the declared arm. STREAM value is the
 * String on a complete line; EOF and checked IoError are explicit. CHANNEL
 * and TASK value is materialized according to that capability's value graph.
 * A cancelled/failed TASK returns explicit error, never a synthetic result. */
typedef struct {
    int64_t ordinal, kind, status, value;
    OresSourceErrorV1 error;
} OresSourceMixedReceiptV2;
int32_t ores_source_cli_channel_new_v2(uint64_t capacity, const OresSourceValueLayoutV2* layout, int64_t* out);
int32_t ores_source_cli_channel_write_v2(int64_t channel, int64_t value, const OresSourceValueAccessV2* access, int64_t pc);
int32_t ores_source_cli_channel_write_result_v2(void);
/* Atomic probe. Full/Closed leave the evaluated owner untouched. Only
 * Accepted freezes it into the channel. */
enum { ORES_SOURCE_TRY_WRITE_ACCEPTED = 1, ORES_SOURCE_TRY_WRITE_FULL = 2, ORES_SOURCE_TRY_WRITE_CLOSED = 3 };
int32_t ores_source_cli_channel_try_write_v2(int64_t channel, int64_t value,
    const OresSourceValueAccessV2* access, int64_t* outcome);
int32_t ores_source_cli_channel_depth_v2(int64_t channel, int64_t* out);
int32_t ores_source_cli_channel_try_read_v2(int64_t channel, const OresSourceValueAccessV2* access,
    int64_t* ready, int64_t* out, OresSourceErrorV1* error);
int32_t ores_source_cli_channel_close_v2(int64_t channel);
/* Gives a channel that carries one value to the task `future`, which captured it
 * and takes the value with try_read. The channel goes away once the value is
 * read, or with the task if that never happens, and not only with the caller. */
int32_t atto_source_channel_hand_over_v1(int64_t channel, int64_t future);
/* 1 once the channel is closed, also while it still holds values. */
int32_t atto_source_channel_is_closed_v1(int64_t channel, int64_t *out);
/* Add checked ordinary failure receipts without changing the existing ABI. */
int32_t ores_source_cli_channel_write_checked_result_v2(OresSourceErrorV1* error);
int32_t ores_source_cli_channel_read_checked_result_v2(const OresSourceValueAccessV2* access,
    int64_t* out, OresSourceErrorV1* error);

int32_t ores_source_cli_channel_read_v2(int64_t channel, int64_t pc);
int32_t ores_source_cli_channel_read_result_v2(const OresSourceValueAccessV2* access, int64_t* out);
/* `nb readch` and `nb writech`: start the operation and give a handle that is
 * awaited, selected and dropped like that of a task. The value of a write is
 * given up here, and its handle gives 0. */
int32_t atto_source_channel_start_read_v1(int64_t channel, int64_t* out_future);
int32_t atto_source_channel_start_write_v1(int64_t channel, int64_t value, const OresSourceValueAccessV2* access,
    int64_t* out_future);
int32_t ores_source_cli_select_mixed_v2(const OresSourceSelectArmV2* arms, uint64_t count, int64_t cursor, int64_t pc);
int32_t ores_source_cli_select_mixed_result_v2(const OresSourceValueAccessV2* access, OresSourceMixedReceiptV2* out);
/* Root and task callbacks use the existing CLI stdio/tail/SQLite functions
 * under separate authenticated provider ownership; task scratch has its own
 * scope in both record and String holder for per-row/per-event cleanup. */
int32_t ores_source_cli_task_scratch_begin_v2(OresSourceTaskContextV1*);
int32_t ores_source_cli_task_scratch_end_v2(OresSourceTaskContextV1*);
#ifdef __cplusplus
}
static_assert(sizeof(OresSourceSelectArmV2)==16 && sizeof(OresSourceMixedReceiptV2)==48, "mixed select ABI");
#else
_Static_assert(sizeof(OresSourceSelectArmV2)==16 && sizeof(OresSourceMixedReceiptV2)==48, "mixed select ABI");
#endif
#endif
