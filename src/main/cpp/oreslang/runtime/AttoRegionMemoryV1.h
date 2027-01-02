#pragma once
/* Where a record, string or array region keeps its storage.
 *
 * A region without one uses malloc. A general actor gives its own 32-bit heap
 * (AttoActorMemoryV1.hpp), so what a receive creates is private to the actor,
 * counted against it, and cleared when it is released (spec chapter 27).
 *
 * allocate returns zeroed storage aligned to 16 bytes, or NULL when there is no
 * room; the region then fails as it does when malloc fails. release clears the
 * storage. Only the thread that runs the owner's turn may call either one. */
#include <stddef.h>
#if __STDC_HOSTED__
#include <stdlib.h>
#include <string.h>
#endif

typedef struct AttoRegionMemoryV1 {
    void *context;
    void *(*allocate)(void *context, size_t bytes);
    void (*release)(void *context, void *data);
} AttoRegionMemoryV1;

/* A build without an operating system has no malloc; its regions bring their own. */
#if __STDC_HOSTED__
static inline void *atto_region_take(const AttoRegionMemoryV1 *memory, size_t bytes) {
    return memory ? memory->allocate(memory->context, bytes) : malloc(bytes);
}
static inline void *atto_region_take_zeroed(const AttoRegionMemoryV1 *memory, size_t bytes) {
    return memory ? memory->allocate(memory->context, bytes) : calloc(1, bytes);
}
static inline void atto_region_give(const AttoRegionMemoryV1 *memory, void *data) {
    if (!memory)
        free(data);
    else if (data)
        memory->release(memory->context, data);
}
/* Like realloc: on failure the old storage is unchanged and still owned. */
static inline void *atto_region_grow(const AttoRegionMemoryV1 *memory, void *data, size_t used, size_t bytes) {
    if (!memory)
        return realloc(data, bytes);
    void *grown = memory->allocate(memory->context, bytes);
    if (grown && data) {
        memcpy(grown, data, used);
        memory->release(memory->context, data);
    }
    return grown;
}
#endif
