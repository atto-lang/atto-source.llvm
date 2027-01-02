#include "oreslang/runtime/NativeIntArrayRegion.h"
#include <stdint.h>
#include <stdlib.h>
#include <signal.h>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

/* Never rely on assert(): coverage must survive Release/NDEBUG. */
static void require(int condition) { if (!condition) abort(); }

static void positives(void) {
    OresNativeIntArrayRegion* r = oreslang_int_array_region_open();
    OresNativeIntArrayHandle a = oreslang_int_array_new(r);
    OresNativeIntArrayHandle b = oreslang_int_array_new(r);
    require(a != 0 && b != 0 && a != b);
    require(oreslang_int_array_length(r,a) == 0);
    oreslang_int_array_reserve(r,a,8);
    oreslang_int_array_reserve(r,a,3);
    for (int i = 0; i < 4096; ++i) oreslang_int_array_add(r,a,(int64_t)i-2048);
    require(oreslang_int_array_length(r,a) == 4096);
    for (int i = 0; i < 4096; ++i)
        require(oreslang_int_array_get(r,a,(uint64_t)i) == (int64_t)i - 2048);
    oreslang_int_array_set(r,a,0,INT64_MIN);
    oreslang_int_array_set(r,a,4095,INT64_MAX);
    require(oreslang_int_array_get(r,a,0) == INT64_MIN);
    require(oreslang_int_array_get(r,a,4095) == INT64_MAX);
    int64_t copy = 424242;
    require(oreslang_int_array_try_get_copy(r,a,-1,&copy) == 0);
    require(copy == 424242);
    require(oreslang_int_array_try_get_copy(r,a,4096,&copy) == 0);
    require(copy == 424242);
    require(oreslang_int_array_try_get_copy(r,a,INT64_MAX,&copy) == 0);
    require(copy == 424242);
    require(oreslang_int_array_try_get_copy(r,a,0,&copy) == 1);
    require(copy == INT64_MIN);
    require(oreslang_int_array_try_get_copy(r,a,4095,&copy) == 1);
    require(copy == INT64_MAX);
    oreslang_int_array_add(r,b,99);
    require(oreslang_int_array_get(r,b,0) == 99);
    oreslang_int_array_drop(r,a);
    OresNativeIntArrayHandle fresh = oreslang_int_array_new(r);
    require(fresh != a && fresh != b);
    oreslang_int_array_add(r,fresh,7);
    require(oreslang_int_array_get(r,fresh,0) == 7);
    oreslang_int_array_drop(r,b);
    oreslang_int_array_drop(r,fresh);
    oreslang_int_array_region_close(r);

    /* A new region must not accept tokens issued in the prior one. */
    OresNativeIntArrayRegion* maximum = oreslang_int_array_region_open();
    OresNativeIntArrayHandle largest = oreslang_int_array_new(maximum);
    oreslang_int_array_reserve(maximum,largest,65536);
    for (int i = 0; i < 65536; ++i) oreslang_int_array_add(maximum,largest,i);
    require(oreslang_int_array_length(maximum,largest) == 65536);
    require(oreslang_int_array_get(maximum,largest,65535) == 65535);
    oreslang_int_array_drop(maximum,largest);
    oreslang_int_array_region_close(maximum);
}

/* The additive hosted region limit keeps the original 64-place contract.
 * A forest larger than a legacy destination must transfer atomically into
 * a larger region while preserving every child identity and value. */
static void extended_region_forests(void) {
    OresNativeIntArrayRegion* source = NULL;
    require(oreslang_int_array_try_region_open_with_limit(128, &source) == ORES_NATIVE_ARRAY_OK);
    OresNativeIntArrayRegion* unchanged = source;
    require(oreslang_int_array_try_region_open_with_limit(1025, &unchanged) == ORES_NATIVE_ARRAY_LIMIT);
    require(unchanged == source);
    OresNativeIntArrayHandle parent = oreslang_int_array_new(source);
    for (uint64_t i = 0; i < 100; ++i) {
        OresNativeIntArrayHandle child = oreslang_int_array_new(source);
        oreslang_int_array_add(source, child, (int64_t)i);
        OresNativeIntArrayHandle* child_places[] = {&child};
        require(oreslang_int_array_try_add_owned(source, parent, (int64_t)child,
            1, child_places) == ORES_NATIVE_ARRAY_OK && child == 0);
    }
    OresNativeIntArrayRegion* legacy = oreslang_int_array_region_open();
    OresNativeIntArrayHandle moved = 0;
    OresNativeIntArrayHandle* dest[] = {&moved};
    OresNativeIntArrayHandle* from[] = {&parent};
    require(oreslang_int_array_try_transfer_many(source, legacy, 1, dest, from) == ORES_NATIVE_ARRAY_LIMIT);
    require(parent && !moved && oreslang_int_array_length(source, parent) == 100);
    oreslang_int_array_region_close(legacy);
    OresNativeIntArrayRegion* destination = NULL;
    require(oreslang_int_array_try_region_open_with_limit(128, &destination) == ORES_NATIVE_ARRAY_OK);
    require(oreslang_int_array_try_transfer_many(source, destination, 1, dest, from) == ORES_NATIVE_ARRAY_OK);
    require(!parent && moved);
    for (uint64_t i = 0; i < 100; ++i) {
        OresNativeIntArrayHandle child = (OresNativeIntArrayHandle)oreslang_int_array_get(destination, moved, i);
        require(oreslang_int_array_get(destination, child, 0) == (int64_t)i);
    }
    oreslang_int_array_region_close(source);
    oreslang_int_array_drop(destination, moved);
    OresNativeIntArrayHandle handles[128];
    for (uint64_t i = 0; i < 128; ++i) handles[i] = oreslang_int_array_new(destination);
    OresNativeIntArrayHandle sentinel = 42;
    require(oreslang_int_array_try_new(destination, &sentinel) == ORES_NATIVE_ARRAY_LIMIT && sentinel == 42);
    for (uint64_t i = 0; i < 128; ++i) oreslang_int_array_drop(destination, handles[i]);
    oreslang_int_array_region_close(destination);
}

/* Host ABI only: signed 64-bit boundaries and owned-copy independence. */
static void checked_copy_boundaries(void) {
    OresNativeIntArrayRegion* region = oreslang_int_array_region_open();
    OresNativeIntArrayHandle values = oreslang_int_array_new(region);
    int64_t copied = 123456789;
    require(oreslang_int_array_try_get_copy(region, values, 0, &copied) == 0);
    require(copied == 123456789);
    oreslang_int_array_add(region, values, INT64_MIN);
    oreslang_int_array_add(region, values, INT64_MAX);
    const int64_t misses[] = {
        INT64_MIN, -1, 2, INT32_MAX, (int64_t)UINT32_MAX, INT64_MAX
    };
    for (size_t i = 0; i < sizeof(misses) / sizeof(misses[0]); ++i) {
        require(oreslang_int_array_try_get_copy(region, values, misses[i], &copied) == 0);
        require(copied == 123456789);
    }
    require(oreslang_int_array_try_get_copy(region, values, 0, &copied) == 1);
    require(copied == INT64_MIN);
    require(oreslang_int_array_try_get_copy(region, values, 1, &copied) == 1);
    require(copied == INT64_MAX);
    oreslang_int_array_drop(region, values);
    /* A Copy<int> belongs to the caller, not the retired native array. */
    require(copied == INT64_MAX);
    oreslang_int_array_region_close(region);
}

#if defined(__unix__) || defined(__APPLE__)
static void must_abort(int type) {
    pid_t pid = fork();
    require(pid >= 0);
    if (pid == 0) {
        struct rlimit limit = {0,0};
        setrlimit(RLIMIT_CORE, &limit);
        OresNativeIntArrayRegion* r = oreslang_int_array_region_open();
        OresNativeIntArrayHandle a = oreslang_int_array_new(r);
        OresNativeIntArrayRegion* other = oreslang_int_array_region_open();
        if (type == 0) oreslang_int_array_get(r,a,0);
        else if (type == 1) oreslang_int_array_set(r,a,0,2);
        else if (type == 2) oreslang_int_array_reserve(r,a,65537);
        else if (type == 3) oreslang_int_array_region_close(r);
        else if (type == 4) { oreslang_int_array_drop(r,a); oreslang_int_array_drop(r,a); }
        else if (type == 5) oreslang_int_array_get(other,a,0);
        else if (type == 6) oreslang_int_array_drop(other,a);
        else if (type == 7) oreslang_int_array_get(r,0,0);
        else if (type == 8) oreslang_int_array_get(r,UINT64_MAX,0);
        else if (type == 9) {
            oreslang_int_array_reserve(r,a,65536);
            for (int i = 0; i < 65536; ++i) oreslang_int_array_add(r,a,i);
            oreslang_int_array_add(r,a,1);
        } else if (type == 10) {
            for (int i = 0; i < 64; ++i) (void)oreslang_int_array_new(r);
        } else if (type == 11) {
            for (int i = 0; i < 4; ++i) {
                OresNativeIntArrayHandle h = i == 0 ? a : oreslang_int_array_new(r);
                oreslang_int_array_reserve(r,h,65536);
            }
            OresNativeIntArrayHandle fifth = oreslang_int_array_new(r);
            oreslang_int_array_add(r,fifth,5);
        } else if (type == 12) {
            oreslang_int_array_drop(r,a);
            OresNativeIntArrayHandle fresh = oreslang_int_array_new(r);
            oreslang_int_array_add(r,fresh,2);
            (void)oreslang_int_array_length(r,a);
        } else if (type == 13) {
            oreslang_int_array_add(r,a,1);
            (void)oreslang_int_array_get(r,a,1);
        } else if (type == 14) {
            oreslang_int_array_add(r,a,1);
            oreslang_int_array_set(r,a,1,99);
        }
#ifdef ORESLANG_NATIVE_TEST_TOKEN_EXHAUSTION
        else if (type == 15) {
            oreslang_int_array_test_set_next_token(UINT64_MAX-1);
            (void)oreslang_int_array_new(r);
            (void)oreslang_int_array_new(r);
        }
#endif
        else if (type == 16) {
            int64_t out = 0;
            (void)oreslang_int_array_try_get_copy(other,a,-1,&out);
        } else if (type == 17) {
            (void)oreslang_int_array_try_get_copy(r,a,-1,NULL);
        } else if (type == 18) {
            int64_t out = 0;
            oreslang_int_array_drop(r,a);
            (void)oreslang_int_array_try_get_copy(r,a,-1,&out);
        } else if (type == 19) {
            int64_t out = 0;
            (void)oreslang_int_array_try_get_copy(r,0,INT64_MIN,&out);
        } else if (type == 20) {
            int64_t out = 0;
            (void)oreslang_int_array_try_get_copy(r,UINT64_MAX,INT64_MAX,&out);
        } else if (type == 21) {
            int64_t out = 0;
            oreslang_int_array_drop(r,a);
            OresNativeIntArrayHandle fresh = oreslang_int_array_new(r);
            oreslang_int_array_add(r,fresh,7);
            (void)oreslang_int_array_try_get_copy(r,a,-1,&out);
        } else if (type == 22) {
            int64_t out = 0;
            (void)oreslang_int_array_try_get_copy(NULL,a,-1,&out);
        }
        else abort();
        _exit(0);
    }
    int status = 0;
    require(waitpid(pid, &status, 0) == pid);
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}
#endif

/* clear() keeps the buffer, and also releases arrays owned by the elements. */
static void clear_releases_owned_children(void) {
    OresNativeIntArrayRegion* region = oreslang_int_array_region_open();
    OresNativeIntArrayHandle parent = oreslang_int_array_new(region);
    for (int round = 0; round < 3; ++round) {
        /* 40 children per round pass the 64-place limit unless clear() frees them. */
        for (int64_t i = 0; i < 40; ++i) {
            OresNativeIntArrayHandle child = oreslang_int_array_new(region);
            oreslang_int_array_add(region, child, i);
            OresNativeIntArrayHandle* places[] = {&child};
            require(oreslang_int_array_try_add_owned(region, parent, (int64_t)child, 1, places) ==
                ORES_NATIVE_ARRAY_OK);
        }
        oreslang_int_array_clear(region, parent);
        require(oreslang_int_array_length(region, parent) == 0);
    }
    oreslang_int_array_add(region, parent, 42);
    require(oreslang_int_array_get(region, parent, 0) == 42);
    oreslang_int_array_drop(region, parent);
    oreslang_int_array_region_close(region);
}

/* An array of text keeps its own cells and shows handles. Here the cell of a
 * handle is the handle times 10, and the handle of a cell is the cell plus 1. */
typedef struct { int64_t lost; int room; } Texts;
static int keep(void* owner, int64_t text, int64_t* out_cell) {
    if (!((Texts*)owner)->room) return 0;
    *out_cell = text * 10;
    return 1;
}
static int64_t show(void* owner, int64_t cell) { (void)owner; return cell + 1; }
static void lose(void* owner, int64_t cell) { ((Texts*)owner)->lost += cell; }
static void arrays_hold_text(void) {
    Texts texts = {0, 1};
    const AttoIntArrayTextV1 access = {&texts, keep, show, lose};
    OresNativeIntArrayRegion* region = oreslang_int_array_region_open();
    OresNativeIntArrayHandle array = oreslang_int_array_new(region);
    atto_int_array_hold_text(region, array, &access);
    for (int64_t i = 1; i <= 4; ++i) oreslang_int_array_add(region, array, i);
    int64_t value = 0;
    require(oreslang_int_array_get(region, array, 0) == 11);
    require(oreslang_int_array_try_get_copy(region, array, 1, &value) && value == 21);
    require(atto_int_array_view(region, array)->values[1] == 20 && texts.lost == 0);
    oreslang_int_array_set(region, array, 0, 5);
    require(oreslang_int_array_get(region, array, 0) == 51 && texts.lost == 10);
    require(oreslang_int_array_try_pop_owned(region, array, 0, &value, NULL) && value == 41 && texts.lost == 50);
    /* Without room nothing changes and nothing is lost. */
    texts.room = 0;
    oreslang_int_array_set(region, array, 0, 6);
    require(oreslang_int_array_get(region, array, 0) == 51);
    require(oreslang_int_array_try_add(region, array, 6) == ORES_NATIVE_ARRAY_NO_MEMORY);
    require(oreslang_int_array_length(region, array) == 3 && texts.lost == 50);
    oreslang_int_array_clear(region, array);
    require(texts.lost == 50 + 50 + 20 + 30);
    /* Another array in the same place holds numbers again. */
    oreslang_int_array_drop(region, array);
    array = oreslang_int_array_new(region);
    oreslang_int_array_add(region, array, 7);
    require(oreslang_int_array_get(region, array, 0) == 7);
    oreslang_int_array_drop(region, array);
    oreslang_int_array_region_close(region);
}

int main(void) {
    arrays_hold_text();
    clear_releases_owned_children();
    positives();
    extended_region_forests();
    checked_copy_boundaries();
#if defined(__unix__) || defined(__APPLE__)
    for (int i = 0; i <= 14; ++i) must_abort(i);
    for (int i = 16; i <= 22; ++i) must_abort(i);
#ifdef ORESLANG_NATIVE_TEST_TOKEN_EXHAUSTION
    must_abort(15);
#endif
#endif
    return 0;
}
