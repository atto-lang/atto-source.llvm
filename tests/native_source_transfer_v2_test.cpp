#include "oreslang/runtime/NativeSourceTransferV2.hpp"
#include "oreslang/runtime/NativeIntArrayRegion.h"
#include "oreslang/runtime/NativeRecordRegion.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include <cstdlib>
#include <string_view>
using ores::source_transfer::FrozenValue;
static void require(bool condition) { if (!condition) std::abort(); }
static int32_t size(void *region, int64_t array, int64_t *out) {
    *out = oreslang_int_array_length(static_cast<OresNativeIntArrayRegion *>(region), array);
    return 1;
}
static int32_t get(void *region, int64_t array, int64_t index, int64_t *out) {
    return oreslang_int_array_try_get_copy(static_cast<OresNativeIntArrayRegion *>(region), array, index, out);
}
static int32_t make(void *region, int64_t *out) {
    auto token = oreslang_int_array_new(static_cast<OresNativeIntArrayRegion *>(region));
    *out = static_cast<int64_t>(token);
    return token != 0;
}
static int32_t add(void *region, int64_t array, int64_t value) {
    return oreslang_int_array_try_add(static_cast<OresNativeIntArrayRegion *>(region), array, value) == ORES_NATIVE_ARRAY_OK;
}
static constexpr OresSourceValueNodeV2 nodes[] = {
    {ORES_SOURCE_VALUE_OPTION, 0, 200, 0, 1, 0},
    {ORES_SOURCE_VALUE_RESULT, 0, 201, 1, 2, 0},
    {ORES_SOURCE_VALUE_ARRAY, 0, 0, 3, 1, 0},
    {ORES_SOURCE_VALUE_RECORD, 0, 202, 4, 3, 2},
    {ORES_SOURCE_VALUE_STRING, 0, 0, 0, 0, 0},
    {ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0},
    {ORES_SOURCE_VALUE_BOOL, 0, 0, 0, 0, 0}
};
static constexpr uint64_t edges[] = {1, 2, 4, 3, 4, 5, 6};
static constexpr OresSourceValueLayoutV2 layout{nodes, 7, edges, 7, 0};
static void binary_owner_transfer() {
    using namespace ores::source_bytes;
    const OresSourceValueNodeV2 node{ORES_SOURCE_VALUE_BYTES, 0, 0, 0, 0, 0};
    const OresSourceValueLayoutV2 layout{&node, 1, nullptr, 0, 0};
    FrozenValue frozen;
    int64_t original = 0, value = 0;
    {
        Region source;
        Scope scope(source);
        const int64_t data[] = {0, 255, 13, 10};
        require(ores_source_bytes_from_list(data, 4, &original));
        require(ores::source_transfer::freeze_owned(layout, nullptr, original, frozen));
        require(!ores_source_bytes_size(original, &value));
    }
    {
        Region target;
        Scope scope(target);
        int64_t restored = 0;
        require(ores::source_transfer::thaw(layout, nullptr, frozen, restored));
        require(restored != original && ores_source_bytes_byte_at(restored, 1, &value) && value == 255);
        require(ores_source_bytes_close(restored));
    }
}
static int64_t text(std::string_view value) { return ores_string_region_owned_copy(value.data(), value.size()); }
static bool reads(int64_t handle, std::string_view expected) {
    const char *bytes = nullptr;
    size_t length = 0;
    return ores_string_region_view(handle, &bytes, &length) && std::string_view(bytes, length) == expected;
}
// Copies a value into a new generation of records, as a task that takes it over does.
static int64_t copied(const OresSourceValueLayoutV2 &layout, int64_t value) {
    FrozenValue frozen;
    require(ores::source_transfer::freeze(layout, nullptr, value, frozen));
    require(ores_record_region_end() == 0 && ores_string_region_end() == 0);
    require(ores_record_region_begin() == 0 && ores_string_region_begin(0) == 0);
    int64_t restored = 0;
    require(ores::source_transfer::thaw(layout, nullptr, frozen, restored));
    return restored;
}
static void errors_and_functions() {
    constexpr int64_t error = INT64_C(1) << 25, has_fields = INT64_C(1) << 61;
    // Class 1 adds nothing. Class 2 adds an int and the error that caused it.
    const OresSourceValueNodeV2 error_nodes[] = {
        {ORES_SOURCE_VALUE_ERROR, 0, error, 0, 2, 0},
        {ORES_SOURCE_VALUE_RECORD, 0, error, 2, 2, 0},
        {ORES_SOURCE_VALUE_RECORD, 0, error, 2, 5, 0},
        {ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0},
        {ORES_SOURCE_VALUE_STRING, 0, 0, 0, 0, 0}};
    const uint64_t error_edges[] = {1, 2, 3, 4, 3, 3, 0};
    OresSourceValueLayoutV2 errors{error_nodes, 5, error_edges, 7, 0};
    require(ores::source_transfer::valid_layout(errors));
    require(ores_record_region_begin() == 0 && ores_string_region_begin(0) == 0);
    const int64_t cause[] = {INT64_C(1) << 32, text("lost")};
    const int64_t whole[] = {has_fields | INT64_C(2) << 32, text("failed"), 2, 7, ores_record_new(error, 2, cause)};
    const auto received = copied(errors, ores_record_new(error, 5, whole));
    require(reads(ores_record_get(received, error, 1), "failed") && ores_record_get(received, error, 3) == 7);
    const auto inner = ores_record_get(received, error, 4);
    require(ores_record_get(inner, error, 0) == INT64_C(1) << 32 && reads(ores_record_get(inner, error, 1), "lost"));
    const int64_t unknown[] = {has_fields | INT64_C(3) << 32, text("no such class"), 0};
    FrozenValue refused;
    require(!ores::source_transfer::freeze(errors, nullptr, ores_record_new(error, 3, unknown), refused));
    // One function adds a number, the other one calls a function that it keeps.
    const OresSourceValueNodeV2 function_nodes[] = {{ORES_SOURCE_VALUE_FUNCTION, 0, 0, 0, 2, 0},
                                                    {ORES_SOURCE_VALUE_RECORD, 0, 300, 2, 1, 0},
                                                    {ORES_SOURCE_VALUE_RECORD, 0, 301, 3, 1, 0},
                                                    {ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0}};
    const uint64_t function_edges[] = {1, 2, 3, 0};
    OresSourceValueLayoutV2 functions{function_nodes, 4, function_edges, 4, 0};
    require(ores::source_transfer::valid_layout(functions));
    const int64_t adds[] = {5};
    const int64_t keeps[] = {ores_record_new(300, 1, adds)};
    const auto outer = copied(functions, ores_record_new(301, 1, keeps));
    require(ores_record_get(ores_record_get(outer, 301, 0), 300, 0) == 5);
    // A record may not contain itself without a function or an error in between.
    const uint64_t cycle[] = {1, 2, 3, 2};
    functions.edges = cycle;
    require(!ores::source_transfer::valid_layout(functions));
    require(ores_record_region_end() == 0 && ores_string_region_end() == 0);
}
int main() {
    binary_owner_transfer();
    errors_and_functions();
    require(ores::source_transfer::valid_layout(layout));
    auto bad = layout;
    const uint64_t cycle[] = {0, 2, 4, 3, 4, 5, 6};
    bad.edges = cycle;
    require(!ores::source_transfer::valid_layout(bad));
    bad.edges = edges;
    bad.edge_count = 6;
    require(!ores::source_transfer::valid_layout(bad));
    require(ores_record_region_begin() == 0 && ores_string_region_begin(0) == 0);
    auto *source = oreslang_int_array_region_open();
    OresSourceValueAccessV2 from{source, size, get, make, add};
    int64_t array = 0;
    require(make(source, &array));
    for (int64_t i = 0; i < 2; ++i) {
        const int64_t values[] = {ores_string_literal("caf\303\251\0x", 7), i, 1};
        const auto record = ores_record_new_mutable(202, 3, values, 2);
        require(record > 0 && add(source, array, record));
    }
    const int64_t ok_fields[] = {1, array};
    const auto ok = ores_record_new(201, 2, ok_fields);
    const int64_t some_fields[] = {1, ok};
    const auto some = ores_record_new(200, 2, some_fields);
    FrozenValue frozen;
    require(ores::source_transfer::freeze(layout, &from, some, frozen));
    // Destroy the complete sending domain before restoring any receiver value.
    oreslang_int_array_drop(source, array);
    oreslang_int_array_region_close(source);
    require(ores_record_region_end() == 0 && ores_string_region_end() == 0);
    require(ores_record_region_begin() == 0 && ores_string_region_begin(0) == 0);
    auto *target = oreslang_int_array_region_open();
    OresSourceValueAccessV2 to{target, size, get, make, add};
    int64_t restored = 0;
    require(ores::source_transfer::thaw(layout, &to, frozen, restored) && restored != some);
    require(ores_record_get(restored, 200, 0) == 1);
    const auto restored_ok = ores_record_get(restored, 200, 1);
    require(ores_record_get(restored_ok, 201, 0) == 1);
    const auto restored_array = ores_record_get(restored_ok, 201, 1);
    require(restored_array != array && oreslang_int_array_length(target, restored_array) == 2);
    for (int64_t i = 0; i < 2; ++i) {
        const auto record = oreslang_int_array_get(target, restored_array, i);
        require(ores_record_get(record, 202, 1) == i && ores_record_get(record, 202, 2) == 1);
        const auto handle = ores_record_get(record, 202, 0);
        const char *bytes = nullptr;
        size_t length = 0;
        require(ores_string_region_view(handle, &bytes, &length));
        require(std::string_view(bytes, length) == std::string_view("caf\303\251\0x", 7));
        require(ores_record_set(record, 202, 1, 42) == 0);
    }
    oreslang_int_array_drop(target, restored_array);
    oreslang_int_array_region_close(target);
    const int64_t none_fields[] = {0, 0};
    const auto none = ores_record_new(200, 2, none_fields);
    FrozenValue empty;
    require(ores::source_transfer::freeze(layout, nullptr, none, empty));
    require(ores::source_transfer::thaw(layout, nullptr, empty, restored));
    require(ores_record_get(restored, 200, 0) == 0 && ores_record_get(restored, 200, 1) == 0);
    require(ores_record_region_end() == 0 && ores_string_region_end() == 0);
}
