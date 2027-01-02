#include "oreslang/runtime/NativeRecordRegion.h"
#include "oreslang/runtime/NativeRecordTextRetention.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Keep ownership checks and their operations live in Release/NDEBUG builds. */
#define require(c) do { if (!(c)) { fprintf(stderr, "retained record line %d: %s\n", __LINE__, #c); abort(); } } while (0)

static int64_t record(int64_t scalar, const char* bytes, size_t length) {
    int64_t fields[] = { scalar, ores_string_region_owned_copy(bytes, length) };
    require(fields[1]);
    int64_t result = ores_record_new(91, 2, fields);
    require(result);
    return result;
}

int main(void) {
    OresRecordRegionRootHolder* holder = NULL;
    require(ores_record_region_root_create(&holder));
    require(ores_record_region_root_attach(holder));
    require(!ores_string_region_begin_outputs(0));
    int64_t zero = 0;
    int64_t cursor = ores_record_new_mutable(90, 1, &zero, 1);
    require(cursor);
    int64_t retained = 0;
    const char bytes[] = { 'a', 0, (char)0xf0, (char)0x9f, (char)0x98, (char)0x80 };
    // One physical retained slot is reused more times than a synchronous
    // arena's total record quota. No scratch record/String escapes.
    for (int64_t i = 0; i < 100000; ++i) {
        require(ores_record_region_scratch_begin_exclusive());
        require(ores_string_region_scratch_begin());
        require(!ores_record_set_scalar(cursor, 90, 0, i));
        int64_t next = 0;
        require(ores_record_retain_flat(record(i, bytes, sizeof bytes), 91, 2, 2, &next));
        if (retained) {
            require(next != retained);
            require(ores_record_get(retained, 91, 0) == i - 1);
            const int64_t independent = ores_record_get_text(retained, 91, 1);
            require(independent);
            require(ores_record_region_retire_flat(retained, 91));
            require(ores_string_equal(independent, ores_string_literal(bytes, sizeof bytes)));
        }
        retained = next;
        require(ores_record_region_scratch_end());
        require(ores_string_region_scratch_end());
    }
    require(ores_record_get(cursor, 90, 0) == 99999);
    require(ores_record_region_scratch_begin_exclusive());
    require(ores_string_region_scratch_begin());
    require(ores_record_region_retire_flat(retained, 91));
    require(ores_record_check(retained, 91)); // stale generation rejected
    require(!ores_record_region_scratch_end());
    require(ores_string_region_scratch_end());
    require(ores_record_region_root_detach(holder));
    require(ores_record_region_root_drop(holder));
    require(!ores_string_region_end());
    puts("retained flat record ownership: 100000 commits, stale token rejected");
    return 0;
}
