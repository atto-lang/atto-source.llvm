/* Native runtime failure-atomic trace admission and deterministic cleanup. */
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned calls, successful, frees, fail_next;
static struct { void *ptr; size_t size; } live[2];
void *__real_calloc(size_t, size_t);
void __real_free(void *);
void *__wrap_calloc(size_t n, size_t s) {
    ++calls;
    if (fail_next) { fail_next = 0; return NULL; }
    assert(s != 0 && n <= SIZE_MAX / s);
    void *p = __real_calloc(n, s);
    assert(p);
    unsigned i = 0;
    while (i < 2 && live[i].ptr) ++i;
    assert(i < 2);
    live[i].ptr = p;
    live[i].size = n * s;
    ++successful;
    return p;
}
void __wrap_free(void *p) {
    unsigned i = 0;
    while (i < 2 && live[i].ptr != p) ++i;
    assert(p && i < 2);
    const volatile unsigned char *bytes = p;
    for (size_t j = 0; j < live[i].size; ++j) assert(bytes[j] == 0);
    live[i].ptr = NULL;
    ++frees;
    __real_free(p);
}
static void unchanged_snapshot(OresActorI64Heap *heap, unsigned capacity) {
    OresActorHeapAccessEvent output[4];
    OresActorHeapAccessSummary summary;
    unsigned char before_output[sizeof(output)], before_summary[sizeof(summary)];
    memset(output, 0xA5, sizeof(output));
    memset(&summary, 0x5A, sizeof(summary));
    memcpy(before_output, output, sizeof(output));
    memcpy(before_summary, &summary, sizeof(summary));
    assert(!ores_actor_i64_heap_trace_snapshot(heap, output, capacity, &summary));
    assert(memcmp(output, before_output, sizeof(output)) == 0);
    assert(memcmp(&summary, before_summary, sizeof(summary)) == 0);
}
int main(void) {
    for (unsigned i = 0; i < 64; ++i) {
        const int retry = (i % 2 == 0);
        unsigned c = calls, a = successful, f = frees;
        OresActorI64Heap *heap = ores_actor_i64_heap_open(21, i + 1, 4);
        assert(heap && calls == c + 1 && successful == a + 1);
        assert(!ores_actor_i64_heap_trace_enable(heap, 0));
        assert(!ores_actor_i64_heap_trace_enable(heap, 65537));
        assert(calls == c + 1);
        fail_next = 1;
        assert(!ores_actor_i64_heap_trace_enable(heap, 4));
        assert(!fail_next && calls == c + 2 && successful == a + 1 && frees == f);
        unchanged_snapshot(heap, 4);
        if (retry) {
            assert(ores_actor_i64_heap_trace_enable(heap, 4));
            assert(!ores_actor_i64_heap_trace_enable(heap, 4));
        }
        assert(calls == c + 2u + (unsigned)retry);
        unsigned baseline = calls;
        OresActorTurn t = ores_actor_i64_heap_enter(heap, 21, i + 1);
        assert(!ores_actor_i64_heap_trace_enable(heap, 4));
        unchanged_snapshot(heap, 4);
        OresActorSlot slot = ores_actor_i64_heap_new(heap, t, 42);
        assert(ores_actor_i64_heap_read(heap, t, slot) == 42);
        ores_actor_i64_heap_drop(heap, t, slot);
        ores_actor_i64_heap_leave(heap, t);
        assert(!ores_actor_i64_heap_trace_enable(heap, 4));
        unchanged_snapshot(heap, 2);
        if (retry) {
            OresActorHeapAccessEvent output[4];
            OresActorHeapAccessSummary summary = {0};
            assert(ores_actor_i64_heap_trace_snapshot(heap, output, 4, &summary));
            assert(summary.enabled && summary.stored == 3 && summary.capacity == 4 && summary.dropped == 0);
            assert(output[0].kind == ORES_ACTOR_HEAP_ACCESS_ALLOC);
            assert(output[1].kind == ORES_ACTOR_HEAP_ACCESS_READ);
            assert(output[2].kind == ORES_ACTOR_HEAP_ACCESS_DROP);
        } else unchanged_snapshot(heap, 4);
        ores_actor_i64_heap_retire(heap);
        assert(!ores_actor_i64_heap_trace_enable(heap, 4));
        OresActorTurn refused = {123, 456};
        assert(!ores_actor_i64_heap_try_enter(heap, 21, i + 1, &refused));
        assert(refused.domain == 123 && refused.epoch == 456);
        assert(calls == baseline && frees == f);
        assert(ores_actor_i64_heap_try_destroy(heap));
        assert(frees == f + 1u + (unsigned)retry);
        assert(!live[0].ptr && !live[1].ptr);
    }
    assert(calls == 160 && successful == 96 && frees == 96);
    printf("LLVM_TRACE_FAILURE_PASS rounds=64 injected_failures=64 retries=32 calloc_attempts=%u successful=%u scrubbed_frees=%u\n", calls, successful, frees);
    return 0;
}
