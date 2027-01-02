#ifndef ATTO_NATIVE_STRING_ARRAY_CODEC_H
#define ATTO_NATIVE_STRING_ARRAY_CODEC_H
#include "oreslang/runtime/NativeIntArrayRegion.h"
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Decode fills a fresh, unpublished checked array owner. The caller retires
 * that owner on failure. Status 1 succeeds; 0 is a runtime failure. */
int32_t ores_string_region_decode_codepoints(int64_t text, OresNativeIntArrayRegion* region,
    OresNativeIntArrayHandle empty_array);
/* 1 publishes owned String, 2 is an invalid Unicode scalar (typed Err),
 * 0 a runtime failure. Output unchanged on failure. */
int32_t ores_string_region_encode_codepoints(OresNativeIntArrayRegion* region,
    OresNativeIntArrayHandle array, int64_t* out);
#ifdef __cplusplus
}
#endif
#endif
