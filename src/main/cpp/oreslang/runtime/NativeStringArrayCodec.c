#include "oreslang/runtime/NativeStringArrayCodec.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include <stdlib.h>

enum { MAX_CODEPOINTS = 1048576, MAX_UTF8_BYTES = 4 * MAX_CODEPOINTS };

static unsigned scalar_width(int64_t scalar) {
    if (scalar < 0 || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return 0;
    if (scalar <= 0x7f) return 1;
    if (scalar <= 0x7ff) return 2;
    return scalar <= 0xffff ? 3 : 4;
}

static int decode_scalar(const unsigned char* bytes, size_t size, size_t* offset, int64_t* out) {
    if (*offset >= size) return 0;
    const unsigned char lead = bytes[(*offset)++];
    if (lead <= 0x7f) { *out = lead; return 1; }
    unsigned rest;
    int64_t scalar;
    if (lead >= 0xc2 && lead <= 0xdf) { rest = 1; scalar = lead & 31; }
    else if (lead >= 0xe0 && lead <= 0xef) { rest = 2; scalar = lead & 15; }
    else if (lead >= 0xf0 && lead <= 0xf4) { rest = 3; scalar = lead & 7; }
    else return 0;
    if (rest > size - *offset) return 0;
    for (unsigned i = 0; i < rest; ++i) {
        const unsigned char byte = bytes[(*offset)++];
        if ((byte & 0xc0) != 0x80) return 0;
        scalar = (scalar << 6) | (byte & 63);
    }
    if (scalar_width(scalar) != rest + 1) return 0;
    *out = scalar;
    return 1;
}

int32_t ores_string_region_decode_codepoints(int64_t text, OresNativeIntArrayRegion* region,
        OresNativeIntArrayHandle empty_array) {
    if (!region || !empty_array || oreslang_int_array_length(region, empty_array) != 0) return 0;
    const char* raw = NULL;
    size_t size = 0;
    if (!ores_string_region_view(text, &raw, &size) || size > MAX_UTF8_BYTES) return 0;
    const unsigned char* bytes = (const unsigned char*)raw;
    size_t offset = 0;
    unsigned count = 0;
    int64_t scalar = 0;
    // Validate before any mutation. Resource failure in the second pass
    // leaves only the caller's unpublished array for failure cleanup.
    while (offset < size) {
        if (count == MAX_CODEPOINTS || !decode_scalar(bytes, size, &offset, &scalar)) return 0;
        ++count;
    }
    offset = 0;
    while (offset < size) {
        if (!decode_scalar(bytes, size, &offset, &scalar)
                || oreslang_int_array_try_add(region, empty_array, scalar) != ORES_NATIVE_ARRAY_OK)
            return 0;
    }
    return 1;
}

static void encode_scalar(unsigned char* bytes, unsigned width, uint32_t scalar) {
    if (width == 1) { bytes[0] = (unsigned char)scalar; return; }
    for (unsigned i = width - 1; i > 0; --i) {
        bytes[i] = (unsigned char)(0x80 | (scalar & 63));
        scalar >>= 6;
    }
    const unsigned char prefix = width == 2 ? 0xc0 : width == 3 ? 0xe0 : 0xf0;
    bytes[0] = (unsigned char)(prefix | scalar);
}

int32_t ores_string_region_encode_codepoints(OresNativeIntArrayRegion* region,
        OresNativeIntArrayHandle array, int64_t* out) {
    if (!region || !array || !out || !ores_string_region_is_healthy()) return 0;
    const uint64_t count = oreslang_int_array_length(region, array);
    if (count > MAX_CODEPOINTS) return 0;
    size_t size = 0;
    for (uint64_t i = 0; i < count; ++i) {
        int64_t scalar = 0;
        if (!oreslang_int_array_try_get_copy(region, array, (int64_t)i, &scalar)) return 0;
        unsigned width = scalar_width(scalar);
        if (!width) return 2;
        if (width > MAX_UTF8_BYTES - size) return 0;
        size += width;
    }
    unsigned char* bytes = malloc(size ? size : 1);
    if (!bytes) return 0;
    size_t offset = 0;
    for (uint64_t i = 0; i < count; ++i) {
        int64_t scalar = 0;
        if (!oreslang_int_array_try_get_copy(region, array, (int64_t)i, &scalar)) {
            free(bytes);
            return 0;
        }
        unsigned width = scalar_width(scalar);
        if (!width || width > size - offset) { free(bytes); return 0; }
        encode_scalar(bytes + offset, width, (uint32_t)scalar);
        offset += width;
    }
    if (offset != size) { free(bytes); return 0; }
    int64_t handle = ores_string_region_owned_copy((const char*)bytes, size);
    free(bytes);
    if (!handle) return 0;
    *out = handle;
    return 1;
}
