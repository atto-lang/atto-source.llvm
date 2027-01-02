#ifndef ORES_NATIVE_SOURCE_ROOT_V1_H
#define ORES_NATIVE_SOURCE_ROOT_V1_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Runtime-private native ABI. No source path, raw fd, sqlite3 pointer or
 * continuation ticket is exposed to guest values. All values are checked
 * context-owned capability handles or checked invocation String handles. */
typedef struct OresSourceRootContextV1 OresSourceRootContextV1;
/* THROWN is a stage callback's graph-handled source exception, distinct
 * from panic/fatal failure. A task callback returns THROWN or RAISED with its
 * Error record in the result slot; FAILED is a panic. OP_RAISED hands a raised
 * child error to the parent task. */
enum { ORES_SOURCE_ROOT_FAILED = 0, ORES_SOURCE_ROOT_SUSPENDED = 1,
       ORES_SOURCE_ROOT_COMPLETED = 2, ORES_SOURCE_ROOT_THROWN = 3,
       ORES_SOURCE_ROOT_RAISED = 4 };
enum { ORES_SOURCE_OP_DENIED = 0, ORES_SOURCE_OP_OK = 1, ORES_SOURCE_OP_ERROR = 2,
       ORES_SOURCE_OP_RAISED = 3 };
enum { ORES_SOURCE_AWAIT_DENIED = 0, ORES_SOURCE_AWAIT_READY = 1, ORES_SOURCE_AWAIT_PARKED = 2 };
enum { ORES_SOURCE_LINE_EOF = 0, ORES_SOURCE_LINE_VALUE = 1, ORES_SOURCE_LINE_ERROR = 2 };
/* Failure is materialized by generated code as typed IoError/DbError,
 * preserving its code and message (String), never an empty string sentinel. */
typedef struct {
    int64_t code;
    int64_t message;
} OresSourceErrorV1;
typedef struct {
    int64_t ordinal, kind, text;
    OresSourceErrorV1 error;
} OresSourceLineReceiptV1;
int64_t oreslang_source_main_init(OresSourceRootContextV1 *);
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *, int64_t pc);
void oreslang_source_main_retire(OresSourceRootContextV1 *);
int32_t ores_source_root_storage(OresSourceRootContextV1 *, uint64_t bytes, uint64_t alignment, void **out);
int32_t ores_source_root_set_exit_code(int64_t code);
/* Compiler-owned ephemeral row/event scope. Persistent retained data must
 * be allocated outside scratch or explicitly promoted before retirement. */
int32_t ores_source_root_scratch_begin(OresSourceRootContextV1 *);
int32_t ores_source_root_scratch_end(OresSourceRootContextV1 *);
/* Consume a checked provider exception in the active root/task frame.
 * 1 publishes code and message, 0 indicates no provider exception, -1 is
 * authority/materialization failure. No stale failure crosses a catch. */
int32_t ores_source_cli_take_operation_failure(OresSourceErrorV1 *out);
/* argv excludes executable and trusted launcher options. */
int32_t ores_source_cli_args_count(int64_t *out);
int32_t ores_source_cli_arg(int64_t index, int64_t *out);
/* The stdin stream is a stable borrowed process endpoint. A tail is an
 * owned, read-only complete-line stream; its log snapshot is opaque data. */
int32_t ores_source_cli_stdin(int64_t *out);
int32_t ores_source_cli_tail_open(int64_t path, int64_t window, int64_t *out, OresSourceErrorV1 *error);
int32_t ores_source_cli_tail_initial_count(int64_t tail, int64_t *out);
int32_t ores_source_cli_tail_initial_at(int64_t tail, int64_t index, int64_t *out);
int32_t ores_source_cli_tail_initial_release(int64_t tail);
int32_t ores_source_cli_tail_close(int64_t tail, OresSourceErrorV1 *error);
/* Each plan owns stable stream references (not lexical guest loans). The
 * read/selection invocation commits exactly one complete outcome, preserving
 * the stream ordinal. All waits are scheduler-carrier WAKEs with no service
 * thread. Result consumes the pending receipt. */
int32_t ores_source_cli_select_plan(const int64_t *streams, uint64_t count, int64_t *out);
int32_t ores_source_cli_select_plan_close(int64_t plan);
int32_t ores_source_cli_read_line(int64_t stream, int64_t pc);
/* Nonparking ready-only read, preserving any partial UTF-8/line state. */
int32_t ores_source_cli_try_read_line(int64_t stream, int64_t *ready, OresSourceLineReceiptV1 *out);
/* Exclusive cold subscription. One outstanding demand credit; pending line
 * receipt remains the existing source I/O ABI. */
int32_t ores_source_cli_stream_subscribe(int64_t stream, int64_t max_bytes, int64_t *out);
int32_t ores_source_cli_stream_request(int64_t lease, int64_t credit, OresSourceErrorV1 *error);
int32_t ores_source_cli_stream_next(int64_t lease, int64_t pc);
int32_t ores_source_cli_stream_close(int64_t lease);
int32_t ores_source_cli_select_line(int64_t plan, int64_t pc);
/* Static select retains its fairness cursor in compiler-owned source storage. */
int32_t ores_source_cli_select_once(const int64_t *streams, uint64_t count, int64_t cursor, int64_t pc);
int32_t ores_source_cli_line_result(OresSourceLineReceiptV1 *out);
/* channel 1=stdout, 2=stderr, 3=metadata (stderr alias unless a trusted
 * dedicated sink is configured). Delivery may park but runs on carriers. */
int32_t ores_source_cli_write(int64_t channel, int64_t text, int64_t newline, int64_t pc);
int32_t ores_source_cli_write_result(OresSourceErrorV1 *error);
/* Generic read-only SQLite. SQL and argument bindings originate in actual
 * source. Column index 0-based; binding index 1-based, as SQLite specifies. */
int32_t ores_source_cli_sqlite_open_readonly(int64_t path, int64_t *out, OresSourceErrorV1 *error);
int32_t ores_source_cli_sqlite_prepare(int64_t connection, int64_t sql, int64_t *out,
                                       OresSourceErrorV1 *error);
int32_t ores_source_cli_sqlite_bind_text(int64_t statement, int64_t index, int64_t value,
                                         OresSourceErrorV1 *error);
int32_t ores_source_cli_sqlite_step(int64_t statement, int64_t *row, OresSourceErrorV1 *error);
int32_t ores_source_cli_sqlite_column_text(int64_t statement, int64_t index, int64_t *out,
                                           OresSourceErrorV1 *error);
int32_t ores_source_cli_sqlite_statement_close(int64_t statement, OresSourceErrorV1 *error);
int32_t ores_source_cli_sqlite_connection_close(int64_t connection, OresSourceErrorV1 *error);
#ifdef __cplusplus
}
static_assert(sizeof(OresSourceErrorV1) == 16, "source error ABI");
static_assert(sizeof(OresSourceLineReceiptV1) == 40, "source line receipt ABI");
#else
_Static_assert(sizeof(OresSourceErrorV1) == 16, "source error ABI");
_Static_assert(sizeof(OresSourceLineReceiptV1) == 40, "source line receipt ABI");
#endif
#endif
