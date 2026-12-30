#include "oreslang/runtime/NativeStringArrayCodec.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include <assert.h>

int main(void) {
    assert(!ores_string_region_begin(0));
    OresNativeIntArrayRegion* region = oreslang_int_array_region_open();
    assert(region);
    OresNativeIntArrayHandle values = oreslang_int_array_new(region);
    const char bytes[] = {0, 'A', (char)0xc3, (char)0xa9,
        (char)0xf0,(char)0x9f,(char)0x98,(char)0x80,
        (char)0xf4,(char)0x8f,(char)0xbf,(char)0xbf};
    int64_t text = ores_string_literal(bytes, sizeof bytes);
    assert(ores_string_region_decode_codepoints(text, region, values));
    assert(oreslang_int_array_length(region, values) == 5);
    const int64_t expected[] = {0, 65, 0xe9, 0x1f600, 0x10ffff};
    for (unsigned i = 0; i < 5; ++i) assert(oreslang_int_array_get(region, values, i) == expected[i]);
    int64_t encoded = -1;
    assert(ores_string_region_encode_codepoints(region, values, &encoded) == 1);
    assert(ores_string_equal(encoded, text));
    int64_t unchanged = -42;
    OresNativeIntArrayHandle invalid = oreslang_int_array_new(region);
    oreslang_int_array_add(region, invalid, 0xd800);
    assert(ores_string_region_encode_codepoints(region, invalid, &unchanged) == 2 && unchanged == -42);
    oreslang_int_array_set(region, invalid, 0, -1);
    assert(ores_string_region_encode_codepoints(region, invalid, &unchanged) == 2 && unchanged == -42);
    oreslang_int_array_set(region, invalid, 0, 0x110000);
    assert(ores_string_region_encode_codepoints(region, invalid, &unchanged) == 2 && unchanged == -42);
    OresNativeIntArrayHandle empty = oreslang_int_array_new(region);
    assert(ores_string_region_encode_codepoints(region, empty, &encoded) == 1);
    assert(ores_string_equal(encoded, ores_string_literal("", 0)));
    const char malformed[] = {(char)0xc0, (char)0x80};
    text = ores_string_literal(malformed, sizeof malformed);
    assert(!ores_string_region_decode_codepoints(text, region, empty));
    assert(!oreslang_int_array_length(region, empty));
    oreslang_int_array_drop(region, empty);
    oreslang_int_array_drop(region, invalid);
    oreslang_int_array_drop(region, values);
    oreslang_int_array_region_close(region);
    assert(!ores_string_region_end());
}
