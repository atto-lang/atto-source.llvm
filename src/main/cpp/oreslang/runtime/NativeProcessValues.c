#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeProcessValues.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include <stdatomic.h>
#include <time.h>

static _Atomic(uint64_t) next_unique_id = 1;

int32_t ores_source_process_unique_id(int64_t* out) {
    if (!out || !ores_string_region_is_healthy()) return 0;
    uint64_t id = atomic_load_explicit(&next_unique_id, memory_order_relaxed);
    do {
        if (!id || id > INT64_MAX) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&next_unique_id, &id, id + 1,
                 memory_order_relaxed, memory_order_relaxed));
    const int64_t value = ores_string_from_i64((int64_t)id);
    if (!value) return 0;
    *out = value;
    return 1;
}

static int32_t clock_value(clockid_t clock, int64_t units_per_second, int64_t nanos_per_unit, int64_t* out) {
    struct timespec time;
    if (!out || clock_gettime(clock, &time) || time.tv_sec < 0 || time.tv_nsec < 0
            || time.tv_nsec >= 1000000000L) return 0;
    const int64_t fraction = time.tv_nsec / nanos_per_unit;
    if ((uint64_t)time.tv_sec > (uint64_t)(INT64_MAX - fraction) / (uint64_t)units_per_second)
        return 0;
    *out = (int64_t)time.tv_sec * units_per_second + fraction;
    return 1;
}

int32_t ores_source_process_monotonic_ns(int64_t* out) {
    return clock_value(CLOCK_MONOTONIC, 1000000000LL, 1, out);
}
int32_t ores_source_process_unix_ms(int64_t* out) {
    return clock_value(CLOCK_REALTIME, 1000, 1000000LL, out);
}
