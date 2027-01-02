#ifndef ATTO_NATIVE_PROCESS_VALUES_H
#define ATTO_NATIVE_PROCESS_VALUES_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Checked compiler-owned process prelude operations. The clock calls do
 * not block or create a worker; String ID requires an active String region.
 * Out parameters stay unchanged on failure. */
int32_t ores_source_process_unique_id(int64_t* out);
int32_t ores_source_process_monotonic_ns(int64_t* out);
int32_t ores_source_process_unix_ms(int64_t* out);
#ifdef __cplusplus
}
#endif
#endif
