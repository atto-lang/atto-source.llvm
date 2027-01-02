#ifndef ORES_SOURCE_BYTES_V1_H
#define ORES_SOURCE_BYTES_V1_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Runtime-private ABI. Every handle denotes a live affine Bytes owner in
 * the authenticated current source region. Values are immutable and binary
 * safe; operations never interpret their contents as text. Success=1,
 * invalid handle/bounds/finite resource budget=0. */
int32_t ores_source_bytes_empty(int64_t *out);
int32_t ores_source_bytes_from_string(int64_t string, int64_t *out);
int32_t ores_source_bytes_from_list(const int64_t *values, uint64_t count, int64_t *out);
int32_t ores_source_bytes_size(int64_t bytes, int64_t *out);
int32_t ores_source_bytes_byte_at(int64_t bytes, int64_t index, int64_t *out);
int32_t ores_source_bytes_index_of(int64_t bytes, int64_t byte, int64_t from, int64_t *out);
int32_t ores_source_bytes_slice(int64_t bytes, int64_t start, int64_t end, int64_t *out);
int32_t ores_source_bytes_concat(int64_t left, int64_t right, int64_t *out);
int32_t ores_source_bytes_equals(int64_t left, int64_t right, int64_t *out);
int32_t ores_source_bytes_copy(int64_t bytes, int64_t *out);
int32_t ores_source_bytes_take(int64_t bytes, int64_t *out);
int32_t ores_source_bytes_join(const int64_t *parts, uint64_t count, int64_t *out);
int32_t ores_source_bytes_close(int64_t bytes);
#ifdef __cplusplus
}
#endif
#endif
