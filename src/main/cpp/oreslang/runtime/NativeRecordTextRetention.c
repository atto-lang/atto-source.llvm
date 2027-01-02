#include "NativeRecordTextRetention.h"
#include "NativeRecordRegion.h"
#include "NativeStringRegion.h"
#include "NativeStringRegionInternal.h"
#include <stddef.h>
extern int ores_string_region_view(int64_t handle, const char** bytes, size_t* length);

int32_t ores_record_retain_flat(int64_t handle, int64_t schema, uint64_t fields,
    uint64_t text_mask, int64_t* out) {
    return ores_record_region_retain_flat(handle, schema, fields, text_mask, ores_string_region_view, out);
}

int64_t ores_record_get_text(int64_t handle, int64_t schema, int64_t field) {
    const char* bytes;
    size_t length;
    const int32_t status = ores_record_region_retained_text(handle, schema, field, &bytes, &length);
    if (status == 1) return ores_string_region_owned_copy(bytes, length);
    if (status == 2) return ores_record_get(handle, schema, field);
    return 0;
}
