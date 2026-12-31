/* Provider ABI control. This is not a compiled Atto application and never
 * implements JSON, correlation, or enrichment logic. */
#include "oreslang/runtime/NativeSourceRootV1.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include "oreslang/runtime/NativeStringSplit.h"
#include <stdlib.h>
#include <string.h>
#define require(value)                                                                                       \
    do {                                                                                                     \
        if (!(value))                                                                                        \
            abort();                                                                                         \
    } while (0)
struct State {
    int64_t tail, stdin_stream, plan, database, cursor;
    int once;
};
static struct State *storage(OresSourceRootContextV1 *root) {
    struct State *state = NULL;
    require(ores_source_root_storage(root, sizeof(*state), 8, (void **)&state) == ORES_SOURCE_OP_OK);
    return state;
}
static int64_t text(const char *value) {
    return ores_string_literal(value, (int64_t)strlen(value));
}
static void equal(int64_t value, const char *expected) {
    const char *data = NULL;
    size_t size = 0;
    require(ores_string_region_view(value, &data, &size));
    require(size == strlen(expected) && !memcmp(data, expected, size));
}
__attribute__((constructor)) static void outside_root(void) {
    int64_t sentinel = 7;
    require(ores_source_cli_args_count(&sentinel) == ORES_SOURCE_OP_DENIED && sentinel == 7);
}
static int64_t next(OresSourceRootContextV1 *root);
static int64_t consumed(OresSourceRootContextV1 *root) {
    OresSourceLineReceiptV1 line = {0};
    require(ores_source_cli_line_result(&line) == ORES_SOURCE_OP_OK);
    if (line.kind == ORES_SOURCE_LINE_ERROR) {
        require(line.error.code != 0 && line.error.message != 0);
        require(ores_source_root_set_exit_code(9) == ORES_SOURCE_OP_OK);
        return ORES_SOURCE_ROOT_COMPLETED;
    }
    if (line.kind == ORES_SOURCE_LINE_EOF) {
        require(line.ordinal == 0 && line.text == 0);
        return ORES_SOURCE_ROOT_COMPLETED;
    }
    require(line.kind == ORES_SOURCE_LINE_VALUE && line.text != 0 &&
            (line.ordinal == 0 || line.ordinal == 1));
    storage(root)->cursor = (line.ordinal + 1) % 2;
    int32_t status = ores_source_cli_write(1, line.text, 1, 2);
    if (status == ORES_SOURCE_AWAIT_PARKED)
        return ORES_SOURCE_ROOT_SUSPENDED;
    require(status == ORES_SOURCE_AWAIT_READY);
    OresSourceErrorV1 error = {0};
    require(ores_source_cli_write_result(&error) == ORES_SOURCE_OP_OK);
    return next(root);
}
static int64_t next(OresSourceRootContextV1 *root) {
    struct State *state = storage(root);
    const int64_t streams[] = {state->stdin_stream, state->tail};
    const int32_t outcome = state->once ? ores_source_cli_select_once(streams, 2, state->cursor, 1)
                                        : ores_source_cli_select_line(state->plan, 1);
    if (outcome == ORES_SOURCE_AWAIT_PARKED)
        return ORES_SOURCE_ROOT_SUSPENDED;
    require(outcome == ORES_SOURCE_AWAIT_READY);
    return consumed(root);
}
/* The builder must link the split runtime that compiled guests call. */
static void split_pieces(void) {
    OresNativeIntArrayRegion *arrays = oreslang_int_array_region_open();
    require(arrays);
    const uint64_t pieces = oreslang_int_array_new(arrays);
    require(ores_string_split_literal(arrays, pieces, text("a.b..c"), text(".")) == ORES_NATIVE_ARRAY_OK);
    require(oreslang_int_array_length(arrays, pieces) == 4);
    equal(oreslang_int_array_get(arrays, pieces, 1), "b");
    equal(oreslang_int_array_get(arrays, pieces, 2), "");
    oreslang_int_array_drop(arrays, pieces);
    oreslang_int_array_region_close(arrays);
}
int64_t oreslang_source_main_init(OresSourceRootContextV1 *root) {
    split_pieces();
    struct State *state = storage(root);
    int64_t argc = 0, path = 0, tail = 0, stdin_handle = 0, count = 0, statement = 0, row = 0, value = 0;
    OresSourceErrorV1 error = {0};
    require(ores_source_cli_args_count(&argc) == ORES_SOURCE_OP_OK && (argc == 2 || argc == 3));
    if (argc == 3) {
        require(ores_source_cli_arg(2, &value) == ORES_SOURCE_OP_OK);
        equal(value, "once");
        state->once = 1;
    }
    int64_t unauthorized = 73;
    require(ores_source_cli_sqlite_open_readonly(text("/dev/null"), &unauthorized, &error) ==
                ORES_SOURCE_OP_ERROR &&
            unauthorized == 73 && error.code != 0 && error.message != 0);
    require(ores_source_cli_arg(0, &path) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_sqlite_open_readonly(path, &state->database, &error) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_sqlite_prepare(state->database, text("DELETE FROM probe"), &statement, &error) ==
            ORES_SOURCE_OP_ERROR);
    require(ores_source_cli_sqlite_prepare(state->database, text("SELECT value FROM probe WHERE id=?1"),
                                           &statement, &error) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_sqlite_bind_text(statement, 1, text("key"), &error) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_sqlite_step(statement, &row, &error) == ORES_SOURCE_OP_OK && row == 1);
    require(ores_source_cli_sqlite_column_text(statement, 0, &value, &error) == ORES_SOURCE_OP_OK);
    equal(value, "db-value");
    require(ores_source_cli_sqlite_step(statement, &row, &error) == ORES_SOURCE_OP_OK && row == 0);
    require(ores_source_cli_sqlite_statement_close(statement, &error) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_arg(1, &path) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_tail_open(path, 1, &tail, &error) == ORES_SOURCE_OP_OK);
    state->tail = tail;
    require(ores_source_cli_tail_initial_count(tail, &count) == ORES_SOURCE_OP_OK && count == 1);
    require(ores_source_cli_tail_initial_at(tail, 0, &value) == ORES_SOURCE_OP_OK);
    equal(value, "seed");
    require(ores_source_cli_tail_initial_release(tail) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_stdin(&stdin_handle) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_stdin(&value) == ORES_SOURCE_OP_OK && value == stdin_handle);
    state->stdin_stream = stdin_handle;
    const int64_t streams[] = {stdin_handle, tail};
    if (!state->once)
        require(ores_source_cli_select_plan(streams, 2, &state->plan) == ORES_SOURCE_OP_OK);
    require(ores_source_cli_write(2, text("ready"), 1, 3) == ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_write_result(&error) == ORES_SOURCE_OP_OK);
    return next(root);
}
int64_t oreslang_source_main_resume(OresSourceRootContextV1 *root, int64_t pc) {
    if (pc == 1)
        return consumed(root);
    require(pc == 2);
    OresSourceErrorV1 error = {0};
    require(ores_source_cli_write_result(&error) == ORES_SOURCE_OP_OK);
    return next(root);
}
void oreslang_source_main_retire(OresSourceRootContextV1 *root) {
    struct State *state = storage(root);
    OresSourceErrorV1 error = {0};
    if (state->plan) {
        const int32_t status = ores_source_cli_select_plan_close(state->plan);
        require(status == ORES_SOURCE_OP_OK || status == ORES_SOURCE_OP_DENIED);
    }
    if (state->tail) {
        const int32_t status = ores_source_cli_tail_close(state->tail, &error);
        require(status == ORES_SOURCE_OP_OK || status == ORES_SOURCE_OP_DENIED);
    }
    if (state->database)
        require(ores_source_cli_sqlite_connection_close(state->database, &error) == ORES_SOURCE_OP_OK);
}
