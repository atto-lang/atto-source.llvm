/* Native host-only qualification: fixed timer storage, no allocator calls
 * after initialization. Linux linker wrapping; not a guest GC certificate. */
#include "oreslang/runtime/NativeTimerWheel.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "timer noalloc check failed at line %d: %s\n", __LINE__, #c); \
    exit(1); \
} } while (0)

typedef struct { size_t m, c, r, a, f; } Counts;
static volatile Counts calls;
void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t s);
void *__real_realloc(void *p, size_t n);
void *__real_aligned_alloc(size_t a, size_t n);
void __real_free(void *p);
void *__wrap_malloc(size_t n) { ++calls.m; return __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t s) { ++calls.c; return __real_calloc(n, s); }
void *__wrap_realloc(void *p, size_t n) { ++calls.r; return __real_realloc(p, n); }
void *__wrap_aligned_alloc(size_t a, size_t n) { ++calls.a; return __real_aligned_alloc(a, n); }
void __wrap_free(void *p) { ++calls.f; __real_free(p); }

static void same(Counts before) {
    CHECK(calls.m == before.m && calls.c == before.c && calls.r == before.r &&
          calls.a == before.a && calls.f == before.f);
}

static void calibrate(void) {
    Counts b = calls;
    void *p = malloc(17), *q = calloc(2, 8), *a = aligned_alloc(16, 32);
    CHECK(p && q && a);
    p = realloc(p, 32);
    CHECK(p);
    free(p); free(q); free(a); free(NULL);
    CHECK(calls.m == b.m + 1 && calls.c == b.c + 1 && calls.r == b.r + 1 &&
          calls.a == b.a + 1 && calls.f == b.f + 4);
}

int main(void) {
    calibrate();
    Counts before = calls;
    OresTimerWheel w;
    OresTimerExpired out[4];
    CHECK(ores_timer_wheel_init(&w, 4, 1, 0));
    CHECK(calls.m == before.m && calls.c == before.c + 6 && calls.r == before.r &&
          calls.a == before.a && calls.f == before.f);
    const Counts ready = calls;
    for (uint64_t i = 1; i <= 10000; ++i) {
        uint64_t h = ores_timer_wheel_arm(&w, i, i);
        uint64_t cancel = ores_timer_wheel_arm(&w, i, i + 10000);
        CHECK(h && cancel && h != cancel);
        CHECK(ores_timer_wheel_is_live(&w, h));
        CHECK(!ores_timer_wheel_arm(&w, UINT64_MAX, 0));
        CHECK(ores_timer_wheel_poll(&w, i, NULL, 0) == 0);
        CHECK(ores_timer_wheel_next_deadline_ns(&w) == i);
        CHECK(ores_timer_wheel_poll(&w, i, out, 1) == 1);
        CHECK(out[0].handle == h && out[0].payload == i && out[0].deadline_ns == i);
        CHECK(!ores_timer_wheel_is_live(&w, h) && !ores_timer_wheel_cancel(&w, h));
        CHECK(ores_timer_wheel_cancel(&w, cancel));
        CHECK(!ores_timer_wheel_is_live(&w, cancel));
        CHECK(ores_timer_wheel_next_deadline_ns(&w) == ORES_TIMER_NO_DEADLINE);
        same(ready);
    }
    const uint64_t last = UINT64_MAX - 1;
    CHECK(ores_timer_wheel_arm(&w, last, 1));
    uint64_t cancel = ores_timer_wheel_arm(&w, last, 2);
    CHECK(cancel && ores_timer_wheel_arm(&w, last, 3));
    CHECK(ores_timer_wheel_arm(&w, last, 4));
    CHECK(!ores_timer_wheel_arm(&w, last, 5));
    CHECK(ores_timer_wheel_poll(&w, UINT64_MAX, out, 1) == 1 && out[0].payload == 1);
    CHECK(ores_timer_wheel_next_deadline_ns(&w) == last);
    CHECK(ores_timer_wheel_cancel(&w, cancel));
    CHECK(ores_timer_wheel_poll(&w, 0, out, 4) == 2);
    CHECK(out[0].payload == 3 && out[1].payload == 4);
    CHECK(ores_timer_wheel_next_deadline_ns(&w) == ORES_TIMER_NO_DEADLINE);
    CHECK(ores_timer_wheel_arm(&w, last, 6));
    CHECK(ores_timer_wheel_next_deadline_ns(&w) == last);
    CHECK(ores_timer_wheel_poll(&w, UINT64_MAX, out, 4) == 1 && out[0].payload == 6);
    CHECK(w.size == 0 && ores_timer_wheel_next_deadline_ns(&w) == ORES_TIMER_NO_DEADLINE);
    same(ready);
    ores_timer_wheel_destroy(&w);
    CHECK(calls.m == ready.m && calls.c == ready.c && calls.r == ready.r &&
          calls.a == ready.a && calls.f == ready.f + 6);
    puts("TIMER_NOALLOC_PASS cycles=10000 post_init_allocations=0 post_init_frees=0");
    return 0;
}
