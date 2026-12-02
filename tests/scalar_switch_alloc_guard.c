/* Linux ELF link-time allocation guard for closed scalar guests.
 * Does not instrument libc internals, arbitrary FFI, or process startup. */
#include <stddef.h>
#include <stdlib.h>
static void forbidden(void) { _Exit(111); }
void *__wrap_malloc(size_t n) { (void)n; forbidden(); return NULL; }
void *__wrap_calloc(size_t n, size_t s) { (void)n; (void)s; forbidden(); return NULL; }
void *__wrap_realloc(void *p, size_t n) { (void)p; (void)n; forbidden(); return NULL; }
void *__wrap_aligned_alloc(size_t a, size_t n) { (void)a; (void)n; forbidden(); return NULL; }
int __wrap_posix_memalign(void **p, size_t a, size_t n) { (void)p; (void)a; (void)n; forbidden(); return 1; }
void __wrap_free(void *p) { (void)p; forbidden(); }
