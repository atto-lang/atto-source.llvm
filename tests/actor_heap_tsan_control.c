/* A race-detector control, not guest code or an allocator implementation. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

static pthread_barrier_t start;
static atomic_uint safe_count;
static volatile unsigned raced_count;
static int race;

static void *worker(void *unused) {
    (void)unused;
    int r = pthread_barrier_wait(&start);
    assert(r == 0 || r == PTHREAD_BARRIER_SERIAL_THREAD);
    if (race) ++raced_count; /* intentional test-only race */
    else atomic_fetch_add_explicit(&safe_count, 1, memory_order_relaxed);
    return NULL;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    assert(strcmp(argv[1], "safe") == 0 || strcmp(argv[1], "race") == 0);
    race = strcmp(argv[1], "race") == 0;
    assert(pthread_barrier_init(&start, NULL, 2) == 0);
    pthread_t a, b;
    assert(pthread_create(&a, NULL, worker, NULL) == 0);
    assert(pthread_create(&b, NULL, worker, NULL) == 0);
    assert(pthread_join(a, NULL) == 0);
    assert(pthread_join(b, NULL) == 0);
    assert(pthread_barrier_destroy(&start) == 0);
    if (!race) assert(atomic_load_explicit(&safe_count, memory_order_relaxed) == 2);
    return 0;
}
