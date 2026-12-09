#ifndef ORESLANG_RUNTIME_NATIVE_TIMER_WHEEL_H
#define ORESLANG_RUNTIME_NATIVE_TIMER_WHEEL_H

/*
 * Allocation-free hierarchical timing wheel: the native runtime's logical
 * timer engine (contracts/v1/TIMER_ENGINE_V1.md). Same algorithm and emission
 * order as the Java backend's OresTimerWheel; independent code, shared
 * conformance vector.
 *
 * Six levels of 64 slots cover 2^36 ticks; later deadlines wait on an overflow
 * list. A timer is placed by the highest 6-bit tick group in which its expiry
 * tick differs from the current tick. Arm/cancel are O(1); advancing jumps
 * between occupied slots via per-level occupancy bitmaps.
 *
 * Records live in six fixed-capacity arrays, owned or caller-provided.
 * Handles are (generation << 32) | (index + 1); 0 is never valid. A slot's
 * generation advances when the record is freed; exhausted slots retire instead
 * of recycling a stale handle.
 *
 * The caller supplies monotonic nanoseconds on every call (virtual clocks are
 * fine). A timer fires on the first poll at or past its deadline, never
 * earlier. Expired timers are emitted in expiry-tick order and, within a tick,
 * in the order they reached it; at most `max` per poll; queued timers remain
 * cancellable until emitted.
 *
 * Not thread-safe: one owner serialises all calls. No call allocates after
 * ores_timer_wheel_init, and no call ever invokes guest code.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ORES_TIMER_WHEEL_LEVELS 6
#define ORES_TIMER_WHEEL_SLOTS 64
#define ORES_TIMER_WHEEL_LISTS (ORES_TIMER_WHEEL_LEVELS * ORES_TIMER_WHEEL_SLOTS + 3)
#define ORES_TIMER_NO_DEADLINE UINT64_MAX

typedef struct OresTimerExpired {
    uint64_t handle;  /* already invalid when returned */
    uint64_t payload;
    uint64_t deadline_ns;
} OresTimerExpired;

/* Borrowed arrays must each have at least capacity elements, be correctly
 * aligned, mutually disjoint and disjoint from the wheel, and remain writable
 * until destroy. One serialized owner only; no handle survives reinitialization. */
typedef struct OresTimerWheelStorage {
    uint32_t capacity;
    uint64_t* deadline;
    uint64_t* payload;
    int32_t* next;
    int32_t* prev;
    int32_t* where;
    uint32_t* generation;
} OresTimerWheelStorage;

typedef struct OresTimerWheel {
    uint64_t tick_ns;
    uint64_t current_tick;
    uint64_t now_ns;
    uint32_t capacity;
    uint32_t size;
    bool owns_storage;
    int32_t free_head;
    int32_t event_level;
    uint64_t* deadline;
    uint64_t* payload;
    int32_t* next;
    int32_t* prev;
    int32_t* where;
    uint32_t* generation;
    int32_t head[ORES_TIMER_WHEEL_LISTS];
    int32_t tail[ORES_TIMER_WHEEL_LISTS];
    uint64_t occupancy[ORES_TIMER_WHEEL_LEVELS];
} OresTimerWheel;

#ifndef ORES_TW_NO_PROTOTYPES
/* Allocates six arrays at initialization. Returns false on bad arguments or OOM. */
bool ores_timer_wheel_init(OresTimerWheel* w, uint32_t capacity,
                           uint64_t tick_ns, uint64_t now_ns);
/* No allocation or free. Invalid descriptors leave w and storage unchanged.
 * Initialize a fresh or destroyed wheel only. Destroy never frees borrowed arrays. */
bool ores_timer_wheel_init_with_storage(OresTimerWheel* w, OresTimerWheelStorage storage,
                                        uint64_t tick_ns, uint64_t now_ns);
void ores_timer_wheel_destroy(OresTimerWheel* w);

/* Absolute monotonic deadline. Returns 0 when no reusable slot remains or
 * the reserved ORES_TIMER_NO_DEADLINE sentinel is supplied. */
uint64_t ores_timer_wheel_arm(OresTimerWheel* w, uint64_t deadline_ns, uint64_t payload);
/* True only if the handle named an armed or queued timer. */
bool ores_timer_wheel_cancel(OresTimerWheel* w, uint64_t handle);
bool ores_timer_wheel_is_live(const OresTimerWheel* w, uint64_t handle);
/* Advance (clamped monotonic) and emit up to max expired timers into out.
 * For positive max, out must point to at least max writable records; NULL is
 * rejected with zero emissions and no wheel change. A zero budget permits NULL
 * and advances the clock without consuming pending records. */
size_t ores_timer_wheel_poll(OresTimerWheel* w, uint64_t now_ns,
                             OresTimerExpired* out, size_t max);
/* now_ns (capped below the sentinel) if timers are due, else a lower bound, or
 * ORES_TIMER_NO_DEADLINE. Never later than the true next deadline. */
uint64_t ores_timer_wheel_next_deadline_ns(OresTimerWheel* w);
#endif /* ORES_TW_NO_PROTOTYPES */

#ifdef __cplusplus
}
#endif

#endif
