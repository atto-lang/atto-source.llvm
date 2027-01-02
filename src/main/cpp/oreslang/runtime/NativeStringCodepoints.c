/* text.codepoints(): append the Unicode scalar values of a String to an
 * Array<int>. Either all of them are added or none is.
 */
#include "oreslang/runtime/NativeIntArrayRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include "oreslang/runtime/NativeStringCodepoints.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/* Reads one scalar and returns its length in bytes. Strings hold valid UTF-8,
 * so anything else means that memory was corrupted.
 */
static size_t scalar_at(const unsigned char *at, size_t left, int64_t *scalar) {
    const unsigned char lead = at[0];
    const size_t length = lead < 0x80 ? 1 : lead < 0xc2 ? 0 : lead < 0xe0 ? 2 :
        lead < 0xf0 ? 3 : lead < 0xf5 ? 4 : 0;
    if (length == 0 || length > left) abort();
    int64_t value = length == 1 ? lead : lead & (0xff >> (length + 1));
    for (size_t i = 1; i < length; ++i) {
        if ((at[i] & 0xc0) != 0x80) abort();
        value = value * 64 + (at[i] & 0x3f);
    }
    if ((length == 3 && value < 0x800) || (length == 4 && value < 0x10000) ||
            (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff) abort();
    *scalar = value;
    return length;
}

OresNativeIntArrayStatus atto_string_add_codepoints(
        OresNativeIntArrayRegion *arrays, uint64_t destination, int64_t text) {
    const char *view = NULL;
    size_t size = 0;
    if (!arrays || !destination || !ores_string_region_view(text, &view, &size)) abort();
    const unsigned char *bytes = (const unsigned char *)view;
    int64_t scalar = 0;
    uint64_t count = 0;
    for (size_t at = 0; at < size; at += scalar_at(bytes + at, size - at, &scalar)) ++count;
    const uint64_t length = (uint64_t)oreslang_int_array_length(arrays, destination);
    if (count > UINT64_MAX - length) return ORES_NATIVE_ARRAY_LIMIT;
    const OresNativeIntArrayStatus status =
        oreslang_int_array_try_reserve(arrays, destination, length + count);
    if (status != ORES_NATIVE_ARRAY_OK) return status;
    for (size_t at = 0; at < size;) {
        at += scalar_at(bytes + at, size - at, &scalar);
        /* The space is reserved, so this can only fail if memory was corrupted. */
        if (oreslang_int_array_try_add(arrays, destination, scalar) != ORES_NATIVE_ARRAY_OK) abort();
    }
    return ORES_NATIVE_ARRAY_OK;
}
