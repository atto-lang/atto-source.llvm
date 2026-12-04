// Linker wrapping covers direct references from the linked guest/object files,
// not allocator calls internal to dynamic libraries or arbitrary syscalls.
#include <stddef.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/mman.h>
void *__wrap_malloc(size_t n) { (void)n; _Exit(86); }
void *__wrap_calloc(size_t n,size_t s) { (void)n; (void)s; _Exit(86); }
void *__wrap_realloc(void *p,size_t n) { (void)p; (void)n; _Exit(86); }
void *__wrap_aligned_alloc(size_t a,size_t n) { (void)a; (void)n; _Exit(86); }
int __wrap_posix_memalign(void **p,size_t a,size_t n) { (void)p; (void)a; (void)n; _Exit(86); }
void *__wrap_mmap(void *p,size_t n,int prot,int flags,int fd,off_t o) {
    (void)p; (void)n; (void)prot; (void)flags; (void)fd; (void)o; _Exit(86);
}
