#ifndef ORESLANG_RUNTIME_NATIVE_REGION_HANDLE_H
#define ORESLANG_RUNTIME_NATIVE_REGION_HANDLE_H
#include <stdint.h>

/* Private record and string handles are (generation << 17) | slot, and always
 * positive as int64_t. A generation is never reused, so a stale handle can
 * never name a later region. Each request takes a new generation: the 46-bit
 * range lasts over two years at one million requests per second. The array
 * handles built in src/nominal_native.rs use the same layout. */
enum { ORES_REGION_SLOT_BITS = 17 };
#define ORES_REGION_SLOT_MASK ((UINT64_C(1) << ORES_REGION_SLOT_BITS) - 1)
#define ORES_REGION_GENERATION_LIMIT ((UINT64_C(1) << (63 - ORES_REGION_SLOT_BITS)) - 1)

static inline int64_t ores_region_handle(uint64_t generation, uint64_t slot) {
    return (int64_t)((generation << ORES_REGION_SLOT_BITS) | slot);
}
static inline uint64_t ores_region_handle_generation(int64_t handle) {
    return (uint64_t)handle >> ORES_REGION_SLOT_BITS;
}
static inline uint32_t ores_region_handle_slot(int64_t handle) {
    return (uint32_t)((uint64_t)handle & ORES_REGION_SLOT_MASK);
}
#endif
