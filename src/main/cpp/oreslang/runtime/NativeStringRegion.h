#ifndef ORESLANG_NATIVE_STRING_REGION_H
#define ORESLANG_NATIVE_STRING_REGION_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Private compiler ABI. Handles cannot cross root invocation/thread boundaries.
 * begin/end belong to the OS wrapper, never guest actor/control callbacks.
 * Every string is an explicit (data, size) span. size is authoritative,
 * embedded NUL bytes are ordinary data, and strlen/sentinel semantics are
 * forbidden for Oreslang string values.
 */
int64_t ores_string_region_begin(int64_t console);
/* Explicit hosted profile: bit 0 stdout, bit 1 shared stderr/metadata. */
int64_t ores_string_region_begin_outputs(int64_t mask);
/* The same for a compiled main. When the region is full, the program prints its
 * queued output and the reason, then aborts. Other regions fail the turn. */
int64_t ores_string_region_begin_guest(int64_t mask);
int64_t ores_string_region_end(void);
/* Frees the strings of one loop round that nothing uses any more, except those in
 * `kept`, which get new handles. Shared literals stay, but may move too. Returns
 * 1 if it freed or moved any. May wait until the writer has passed large text. */
int64_t ores_string_region_mark(void);
int32_t ores_string_region_release(int64_t mark, int64_t *kept, int64_t count);
int32_t ores_string_region_is_healthy(void);
int64_t ores_string_literal(const char *data, int64_t size);
/* Compiled literals only: data must stay valid and unchanged for the life of
 * the program. Repeated evaluations may return the same handle. */
int64_t ores_string_static_literal(const char *data, int64_t size);
int64_t ores_string_concat(int64_t left, int64_t right);
int64_t ores_string_equal(int64_t left, int64_t right);
/* String.length: Unicode scalar count; invalid UTF-8 poisons the region. */
int64_t ores_string_scalar_length(int64_t handle);
int64_t ores_string_starts_with(int64_t text, int64_t prefix);
/* Binary-safe, no-GC String.contains_literal; operates on bounded UTF-8 byte spans. */
int64_t ores_string_contains_literal(int64_t haystack, int64_t needle);
int64_t ores_string_replace_literal(int64_t source, int64_t needle, int64_t replacement);
int64_t ores_string_from_i64(int64_t value);
int64_t ores_string_from_bool(int64_t value);
/* The text of a double given as its 64 bits; see AttoDoubleTextV1.h. */
int64_t atto_string_from_double(int64_t bits);
int64_t ores_string_print(int64_t handle, int64_t newline);
/* Print an int or bool without creating a guest string. */
int64_t ores_string_print_i64(int64_t value, int64_t newline);
int64_t ores_string_print_bool(int64_t value, int64_t newline);
int64_t ores_string_print_error(int64_t handle, int64_t newline);
int64_t ores_string_print_metadata(int64_t handle, int64_t newline);
/* Just before an uncaught throw ends the process: writes "uncaught Error: ",
 * the text and a newline to stderr. */
void ores_string_report_uncaught(int64_t handle);
/* Private variadic display ABI, one bounded record. kinds holds two bits per
 * value, lowest first: 0 checked string handle, 1 int, 2 bool. */
int64_t ores_string_print_values(const int64_t *values, int64_t kinds, int64_t count,
                                 int64_t spaced, int64_t newline);
/* The same with string handles only. */
int64_t ores_string_print_record(const int64_t *handles, int64_t count, int64_t spaced, int64_t newline);
/* Panic path only: drain queued console output before the process aborts.
 * No-op when no console region is active. */
void ores_string_panic_flush(void);
#ifdef __cplusplus
}
#endif
#endif
