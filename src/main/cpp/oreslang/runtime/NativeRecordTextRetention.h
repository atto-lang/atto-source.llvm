#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Typed compiler bridge to exclusive root's retained immutable records. */
int32_t ores_record_retain_flat(int64_t handle, int64_t schema, uint64_t fields,
    uint64_t text_mask, int64_t* out);
int64_t ores_record_get_text(int64_t handle, int64_t schema, int64_t field);
#ifdef __cplusplus
}
#endif
