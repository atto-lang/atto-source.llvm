#ifndef ATTO_NATIVE_STRING_CODEPOINTS_H
#define ATTO_NATIVE_STRING_CODEPOINTS_H
#include "oreslang/runtime/NativeIntArrayRegion.h"
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Appends the Unicode scalar values of `text`, in order, to `destination`. */
OresNativeIntArrayStatus atto_string_add_codepoints(
    OresNativeIntArrayRegion *arrays, uint64_t destination, int64_t text);
#ifdef __cplusplus
}
#endif
#endif
