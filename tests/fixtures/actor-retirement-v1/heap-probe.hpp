// Writes each actor heap's mapping, commit and release to fd 1, in the order they happen.
#pragma once
#include <sys/mman.h>
#include <unistd.h>
#include <cstdio>
#include <mutex>
namespace atto_heap_probe {
struct Heap { void *base = nullptr; unsigned long id = 0; size_t committed = 0; };
inline std::mutex lock;
inline Heap heaps[256];
inline unsigned long next = 0;
inline void say(const char *what, unsigned long id, size_t bytes) {
    char line[96];
    const int length = std::snprintf(line, sizeof line, "~%s %lu %zu\n", what, id, bytes);
    (void)!::write(1, line, static_cast<size_t>(length));
}
inline void *map(void *at, size_t bytes, int protection, int flags, int fd, off_t offset) {
    void *const base = ::mmap(at, bytes, protection, flags, fd, offset);
    if (base == MAP_FAILED || protection != PROT_NONE) return base;
    std::lock_guard<std::mutex> guard(lock);
    for (auto &heap : heaps) if (!heap.base) { heap = {base, ++next, 0}; say("map", heap.id, 0); break; }
    return base;
}
inline int protect(void *at, size_t bytes, int protection) {
    const int result = ::mprotect(at, bytes, protection);
    std::lock_guard<std::mutex> guard(lock);
    for (auto &heap : heaps) if (!result && heap.base && static_cast<char *>(heap.base) + heap.committed == at) { heap.committed += bytes; say("commit", heap.id, heap.committed); }
    return result;
}
inline int unmap(void *base, size_t bytes) {
    const int result = ::munmap(base, bytes);
    std::lock_guard<std::mutex> guard(lock);
    for (auto &heap : heaps) if (heap.base == base) { say("release", heap.id, heap.committed); heap = {}; }
    return result;
}
}
inline void *atto_probe_mmap(void *a, size_t b, int c, int d, int e, off_t f) { return atto_heap_probe::map(a, b, c, d, e, f); }
inline int atto_probe_mprotect(void *a, size_t b, int c) { return atto_heap_probe::protect(a, b, c); }
inline int atto_probe_munmap(void *a, size_t b) { return atto_heap_probe::unmap(a, b); }
#define mmap atto_probe_mmap
#define mprotect atto_probe_mprotect
#define munmap atto_probe_munmap
