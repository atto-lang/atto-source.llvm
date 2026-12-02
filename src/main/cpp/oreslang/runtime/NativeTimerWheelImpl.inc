/* Timer wheel implementation (contracts/v1/TIMER_ENGINE_V1.md), shared by
 * NativeTimerWheel.c (external linkage) and NativeActorScheduler.c (private
 * static copy, so the ~80 existing build lines that compile the scheduler
 * need no new translation unit). Define ORES_TW_API before including. */
#ifndef ORES_TW_API
#define ORES_TW_API
#endif
#include "oreslang/runtime/NativeTimerWheel.h"

#include <stdlib.h>
#include <string.h>

#define ORES_TW_SLOT_BITS 6
#define ORES_TW_SLOTS ORES_TIMER_WHEEL_SLOTS
#define ORES_TW_LEVELS ORES_TIMER_WHEEL_LEVELS
#define ORES_TW_SPAN_BITS (ORES_TW_LEVELS * ORES_TW_SLOT_BITS) /* 36 */
#define ORES_TW_NIL (-1)
#define ORES_TW_FREE (-1)
#define ORES_TW_DUE (ORES_TW_LEVELS * ORES_TW_SLOTS)
#define ORES_TW_CURRENT (ORES_TW_DUE + 1)
#define ORES_TW_OVERFLOW (ORES_TW_DUE + 2)
#define ORES_TW_NONE UINT64_MAX

static uint64_t ores_tw_make_handle(const OresTimerWheel* w, int32_t i) {
    return ((uint64_t)w->generation[i] << 32) | (uint64_t)(i + 1);
}

static int32_t ores_tw_index_of(const OresTimerWheel* w, uint64_t handle) {
    if (!w || !w->capacity) return -1;
    uint64_t low = handle & 0xffffffffu;
    if (low == 0 || low > w->capacity) return -1;
    int32_t i = (int32_t)(low - 1);
    if (w->generation[i] != (uint32_t)(handle >> 32) || w->where[i] == ORES_TW_FREE) return -1;
    return i;
}

static void ores_tw_append(OresTimerWheel* w, int32_t i, int32_t list) {
    w->where[i] = list;
    w->next[i] = ORES_TW_NIL;
    w->prev[i] = w->tail[list];
    if (w->tail[list] != ORES_TW_NIL) w->next[w->tail[list]] = i; else w->head[list] = i;
    w->tail[list] = i;
}

static void ores_tw_unlink_rec(OresTimerWheel* w, int32_t i) {
    int32_t list = w->where[i], p = w->prev[i], n = w->next[i];
    if (p != ORES_TW_NIL) w->next[p] = n; else w->head[list] = n;
    if (n != ORES_TW_NIL) w->prev[n] = p; else w->tail[list] = p;
    if (w->head[list] == ORES_TW_NIL && list < ORES_TW_DUE)
        w->occupancy[list / ORES_TW_SLOTS] &= ~(UINT64_C(1) << (list % ORES_TW_SLOTS));
    w->next[i] = w->prev[i] = ORES_TW_NIL;
}

static int32_t ores_tw_take(OresTimerWheel* w, int32_t list) {
    int32_t first = w->head[list];
    w->head[list] = w->tail[list] = ORES_TW_NIL;
    if (list < ORES_TW_DUE) w->occupancy[list / ORES_TW_SLOTS] &= ~(UINT64_C(1) << (list % ORES_TW_SLOTS));
    return first;
}

static void ores_tw_release(OresTimerWheel* w, int32_t i) {
    w->payload[i] = 0;
    w->where[i] = ORES_TW_FREE;
    w->size--;
    /* Never recycle a generation: retire this slot rather than wrap to 1. */
    if (w->generation[i] == UINT32_MAX) {
        w->generation[i] = 0;
        w->next[i] = ORES_TW_NIL;
        return;
    }
    ++w->generation[i];
    w->next[i] = w->free_head;
    w->free_head = i;
}

/* Cascades must not shortcut to ORES_TW_DUE using the final poll time. */
static void ores_tw_place_by_tick(OresTimerWheel* w, int32_t i) {
    uint64_t e = w->deadline[i] / w->tick_ns;
    if (e <= w->current_tick) { ores_tw_append(w, i, ORES_TW_CURRENT); return; }
    int level = (63 - __builtin_clzll(e ^ w->current_tick)) / ORES_TW_SLOT_BITS;
    if (level >= ORES_TW_LEVELS) { ores_tw_append(w, i, ORES_TW_OVERFLOW); return; }
    int s = (int)((e >> (level * ORES_TW_SLOT_BITS)) & (ORES_TW_SLOTS - 1));
    ores_tw_append(w, i, level * ORES_TW_SLOTS + s);
    w->occupancy[level] |= UINT64_C(1) << s;
}

static void ores_tw_place(OresTimerWheel* w, int32_t i) {
    if (w->deadline[i] <= w->now_ns) ores_tw_append(w, i, ORES_TW_DUE);
    else ores_tw_place_by_tick(w, i);
}

static uint64_t ores_tw_next_event_tick(OresTimerWheel* w) {
    for (int level = 0; level < ORES_TW_LEVELS; level++) {
        uint64_t occ = w->occupancy[level];
        if (occ == 0) continue;
        int shift = level * ORES_TW_SLOT_BITS;
        int cur = (int)((w->current_tick >> shift) & (ORES_TW_SLOTS - 1));
        uint64_t above = cur == ORES_TW_SLOTS - 1 ? 0 : occ & (~UINT64_C(0) << (cur + 1));
        if (above == 0) continue;
        int s = __builtin_ctzll(above);
        w->event_level = level;
        return ((w->current_tick >> (shift + ORES_TW_SLOT_BITS)) << (shift + ORES_TW_SLOT_BITS))
               | ((uint64_t)s << shift);
    }
    if (w->head[ORES_TW_OVERFLOW] != ORES_TW_NIL) {
        w->event_level = -1;
        /* Skip empty overflow epochs, including the last representable epoch.
         * Every overflow record belongs to a strictly later epoch. */
        uint64_t earliest = ORES_TW_NONE;
        for (int32_t i = w->head[ORES_TW_OVERFLOW]; i != ORES_TW_NIL; i = w->next[i]) {
            uint64_t tick = w->deadline[i] / w->tick_ns;
            uint64_t boundary = (tick >> ORES_TW_SPAN_BITS) << ORES_TW_SPAN_BITS;
            if (boundary < earliest) earliest = boundary;
        }
        return earliest;
    }
    return ORES_TW_NONE;
}

static void ores_tw_drain_current(OresTimerWheel* w, bool all) {
    int32_t i = w->head[ORES_TW_CURRENT];
    while (i != ORES_TW_NIL) {
        int32_t n = w->next[i];
        if (all || w->deadline[i] <= w->now_ns) {
            ores_tw_unlink_rec(w, i);
            ores_tw_append(w, i, ORES_TW_DUE);
        }
        i = n;
    }
}

static void ores_tw_advance(OresTimerWheel* w, uint64_t now) {
    if (now < w->now_ns) now = w->now_ns;
    uint64_t target = now / w->tick_ns;
    w->now_ns = now;
    for (;;) {
        uint64_t t = ores_tw_next_event_tick(w);
        if (t == ORES_TW_NONE || t > target) break;
        ores_tw_drain_current(w, true);
        w->current_tick = t;
        int level = w->event_level;
        int32_t list = level < 0 ? ORES_TW_OVERFLOW
            : level * ORES_TW_SLOTS + (int32_t)((t >> (level * ORES_TW_SLOT_BITS)) & (ORES_TW_SLOTS - 1));
        int32_t first = ores_tw_take(w, list);
        while (first != ORES_TW_NIL) {
            int32_t i = first;
            first = w->next[i];
            ores_tw_place_by_tick(w, i);
        }
    }
    if (target > w->current_tick) {
        ores_tw_drain_current(w, true);
        w->current_tick = target;
    }
    ores_tw_drain_current(w, false);
}

ORES_TW_API bool ores_timer_wheel_init_with_storage(OresTimerWheel* w,
                                        OresTimerWheelStorage storage,
                                        uint64_t tick_ns, uint64_t now_ns) {
    if (!w || !storage.capacity || storage.capacity > INT32_MAX || !tick_ns ||
        !storage.deadline || !storage.payload || !storage.next || !storage.prev ||
        !storage.where || !storage.generation) return false;
    memset(w, 0, sizeof(*w));
    w->tick_ns = tick_ns;
    w->now_ns = now_ns;
    w->current_tick = now_ns / tick_ns;
    w->capacity = storage.capacity;
    w->deadline = storage.deadline;
    w->payload = storage.payload;
    w->next = storage.next;
    w->prev = storage.prev;
    w->where = storage.where;
    w->generation = storage.generation;
    for (int k = 0; k < ORES_TIMER_WHEEL_LISTS; k++) w->head[k] = w->tail[k] = ORES_TW_NIL;
    w->free_head = ORES_TW_NIL;
    for (int64_t i = (int64_t)storage.capacity - 1; i >= 0; i--) {
        w->deadline[i] = w->payload[i] = 0;
        w->prev[i] = ORES_TW_NIL;
        w->generation[i] = 1;
        w->where[i] = ORES_TW_FREE;
        w->next[i] = w->free_head;
        w->free_head = (int32_t)i;
    }
    return true;
}

ORES_TW_API bool ores_timer_wheel_init(OresTimerWheel* w, uint32_t capacity,
                           uint64_t tick_ns, uint64_t now_ns) {
    if (!w || capacity == 0 || capacity > INT32_MAX || tick_ns == 0) return false;
    OresTimerWheelStorage storage = {0};
    storage.capacity = capacity;
    storage.deadline = calloc(capacity, sizeof(uint64_t));
    storage.payload = calloc(capacity, sizeof(uint64_t));
    storage.next = calloc(capacity, sizeof(int32_t));
    storage.prev = calloc(capacity, sizeof(int32_t));
    storage.where = calloc(capacity, sizeof(int32_t));
    storage.generation = calloc(capacity, sizeof(uint32_t));
    if (!ores_timer_wheel_init_with_storage(w, storage, tick_ns, now_ns)) {
        free(storage.deadline); free(storage.payload); free(storage.next);
        free(storage.prev); free(storage.where); free(storage.generation);
        memset(w, 0, sizeof(*w));
        w->free_head = ORES_TW_NIL;
        return false;
    }
    w->owns_storage = true;
    return true;
}

ORES_TW_API void ores_timer_wheel_destroy(OresTimerWheel* w) {
    if (!w) return;
    if (w->owns_storage) {
        free(w->deadline); free(w->payload); free(w->next);
        free(w->prev); free(w->where); free(w->generation);
    }
    memset(w, 0, sizeof(*w));
    w->free_head = ORES_TW_NIL;
}

ORES_TW_API uint64_t ores_timer_wheel_arm(OresTimerWheel* w, uint64_t deadline_ns, uint64_t payload) {
    if (!w || !w->capacity || deadline_ns == ORES_TIMER_NO_DEADLINE || w->free_head == ORES_TW_NIL) return 0;
    int32_t i = w->free_head;
    w->free_head = w->next[i];
    w->deadline[i] = deadline_ns;
    w->payload[i] = payload;
    w->size++;
    ores_tw_place(w, i);
    return ores_tw_make_handle(w, i);
}

ORES_TW_API bool ores_timer_wheel_cancel(OresTimerWheel* w, uint64_t handle) {
    int32_t i = ores_tw_index_of(w, handle);
    if (i < 0) return false;
    ores_tw_unlink_rec(w, i);
    ores_tw_release(w, i);
    return true;
}

ORES_TW_API bool ores_timer_wheel_is_live(const OresTimerWheel* w, uint64_t handle) {
    return ores_tw_index_of(w, handle) >= 0;
}

ORES_TW_API size_t ores_timer_wheel_poll(OresTimerWheel* w, uint64_t now_ns,
                             OresTimerExpired* out, size_t max) {
    /* Reject a missing positive-budget output buffer before touching the wheel. */
    if (!w || !w->capacity || (max != 0 && !out)) return 0;
    ores_tw_advance(w, now_ns);
    size_t n = 0;
    while (n < max && w->head[ORES_TW_DUE] != ORES_TW_NIL) {
        int32_t i = w->head[ORES_TW_DUE];
        ores_tw_unlink_rec(w, i);
        out[n].handle = ores_tw_make_handle(w, i);
        out[n].payload = w->payload[i];
        out[n].deadline_ns = w->deadline[i];
        ores_tw_release(w, i);
        n++;
    }
    return n;
}

ORES_TW_API uint64_t ores_timer_wheel_next_deadline_ns(OresTimerWheel* w) {
    if (!w || !w->capacity) return ORES_TIMER_NO_DEADLINE;
    if (w->head[ORES_TW_DUE] != ORES_TW_NIL)
        return w->now_ns == ORES_TIMER_NO_DEADLINE ? ORES_TIMER_NO_DEADLINE - 1 : w->now_ns;
    uint64_t best = ORES_TW_NONE;
    for (int32_t i = w->head[ORES_TW_CURRENT]; i != ORES_TW_NIL; i = w->next[i])
        if (w->deadline[i] < best) best = w->deadline[i];
    if (best != ORES_TW_NONE) return best;
    uint64_t t = ores_tw_next_event_tick(w);
    if (t == ORES_TW_NONE) return ORES_TIMER_NO_DEADLINE;
    return t > (UINT64_MAX - 1) / w->tick_ns ? ORES_TIMER_NO_DEADLINE - 1 : t * w->tick_ns;
}
