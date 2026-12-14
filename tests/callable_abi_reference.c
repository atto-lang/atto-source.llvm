/* Native host witness for handwritten LLVM IR, not Atto guest evidence. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef int64_t (*invoke_fn)(const int64_t *, int64_t);
extern int64_t direct_answer(void);
extern void *allocation_control(void);
extern int64_t capture_add(const int64_t *, int64_t);
extern int64_t capture_sub(const int64_t *, int64_t);
extern int64_t stack_invoke(invoke_fn, int64_t, int64_t);

static unsigned alloc_calls;
static int armed;
extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t, size_t);
extern void *__real_realloc(void *, size_t);
void *__wrap_malloc(size_t n) {
    if (armed) ++alloc_calls;
    return __real_malloc(n);
}
void *__wrap_calloc(size_t n, size_t size) {
    if (armed) ++alloc_calls;
    return __real_calloc(n, size);
}
void *__wrap_realloc(void *p, size_t n) {
    if (armed) ++alloc_calls;
    return __real_realloc(p, n);
}

int main(void) {
    /* Positive control: ensure allocation interception is live. */
    armed = 1;
    void *p = allocation_control();
    armed = 0;
    if (!p || alloc_calls != 1) return 1;
    free(p);
    alloc_calls = 0;
    armed = 1;
    int64_t direct = direct_answer();
    for (int64_t i = 0; i < 10000; ++i) {
        if (stack_invoke(capture_add, i, 42-i) != 42 ||
            stack_invoke(capture_sub, 42+i, i) != 42 ||
            stack_invoke(capture_sub, i, 42+i) != -42) return 2;
    }
    armed = 0;
    if (direct != 42 || alloc_calls != 0) return 3;
    puts("PASS native reference: 30001 calls; zero wrapped allocations");
    return 0;
}
