#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void ores_string_test_set_scratch_generation(uint64_t next);

typedef struct {
    OresDetachedStringRegion* detached;
    int64_t original, view;
} DetachedFixture;

static void* detach_on_carrier(void* raw) {
    DetachedFixture* f = raw;
    char bytes[] = "a\0bc";
    assert(ores_string_region_begin(0) == 0);
    f->original = ores_string_literal(bytes, 4);
    const size_t start = 1, length = 2;
    assert(ores_string_region_publish_views(f->original, &start, &length, 1, &f->view)
        == ORES_STRING_VIEWS_OK);
    assert(!ores_string_region_detach(2, 8));
    assert(ores_string_region_is_healthy());
    f->detached = ores_string_region_detach(64, 8);
    assert(f->detached && !ores_string_region_is_healthy());
    memset(bytes, 'x', sizeof bytes);
    return NULL;
}

static void check_detached_region(void) {
    DetachedFixture f = {0};
    pthread_t first;
    assert(pthread_create(&first, NULL, detach_on_carrier, &f) == 0);
    assert(pthread_join(first, NULL) == 0);
    assert(ores_string_region_begin(0) == 0);
    assert(!ores_string_region_attach(&f.detached) && f.detached);
    assert(ores_string_region_end() == 0);
    assert(ores_string_region_attach(&f.detached) && !f.detached);
    assert(ores_string_equal(f.original, ores_string_literal("a\0bc", 4)));
    assert(ores_string_equal(f.view, ores_string_literal("\0b", 2)));
    assert(ores_string_region_end() == 0);

    assert(pthread_create(&first, NULL, detach_on_carrier, &f) == 0);
    assert(pthread_join(first, NULL) == 0);
    ores_string_region_detached_destroy(f.detached);
}

static void check_root_scratch(void) {
    assert(ores_string_region_begin(0) == 0);
    int64_t persistent = ores_string_literal("persistent", 10);
    for (unsigned i = 0; i < 1000; ++i) {
        assert(ores_string_region_scratch_begin());
        assert(!ores_string_region_scratch_begin());
        int64_t request = ores_string_literal("request", 7);
        assert(request != persistent);
        assert(ores_string_equal(persistent, ores_string_literal("persistent", 10)));
        assert(ores_string_region_scratch_end());
    }
    assert(ores_string_region_scratch_begin());
    int64_t old = ores_string_literal("old", 3);
    OresDetachedStringRegion* detached = ores_string_region_detach(64, 8);
    assert(detached && ores_string_region_attach(&detached));
    assert(ores_string_equal(old, ores_string_literal("old", 3)));
    assert(ores_string_region_scratch_end());
    assert(ores_string_region_scratch_begin());
    int64_t current = ores_string_literal("new", 3);
    assert(old != current);
    assert(!ores_string_equal(old, current));
    assert(!ores_string_region_is_healthy());
    assert(!ores_string_region_scratch_end());
    assert(ores_string_region_end() == 1);
}

static void check_interleaved_scratch(void) {
    assert(ores_string_region_begin(0) == 0);
    int64_t persistent = ores_string_literal("root", 4);
    OresDetachedStringScratch *first = NULL, *second = NULL;
    assert(ores_string_region_scratch_begin());
    char first_bytes[] = "alpha";
    int64_t a = ores_string_literal(first_bytes, 5);
    assert(ores_string_region_scratch_detach(&first));
    memset(first_bytes, 'x', sizeof first_bytes);
    assert(ores_string_region_scratch_begin());
    int64_t b = ores_string_literal("beta", 4);
    assert(b != a);
    assert(!ores_string_region_scratch_attach(&first));
    assert(ores_string_region_scratch_detach(&second));
    OresDetachedStringRegion* root = ores_string_region_detach(64, 8);
    assert(root && ores_string_region_begin(0) == 0);
    assert(ores_string_literal("root", 4));
    assert(!ores_string_region_scratch_attach(&first));
    assert(ores_string_region_end() == 0);
    assert(ores_string_region_attach(&root));
    assert(ores_string_region_scratch_attach(&second) && !second);
    assert(ores_string_equal(b, ores_string_literal("beta", 4)));
    assert(ores_string_equal(persistent, ores_string_literal("root", 4)));
    assert(ores_string_region_scratch_end());
    assert(ores_string_region_scratch_attach(&first) && !first);
    assert(ores_string_equal(a, ores_string_literal("alpha", 5)));
    assert(ores_string_region_scratch_end());
    assert(ores_string_region_end() == 0);
}

/* Requests keep opening after 2^31 and 2^32 generations. A handle from exactly
 * 2^32 generations ago must not match, so the check compares every bit. */
static void check_wide_generations(void) {
    const uint64_t starts[] = {INT32_MAX - UINT64_C(2), UINT32_MAX - UINT64_C(2)};
    assert(ores_string_region_begin(0) == 0);
    for (unsigned i = 0; i < 2; ++i) {
        ores_string_test_set_scratch_generation(starts[i]);
        int64_t previous = 0;
        for (unsigned request = 0; request < 6; ++request) {
            assert(ores_string_region_scratch_begin());
            int64_t text = ores_string_literal("request", 7);
            assert(text > previous);
            assert(ores_string_equal(text, ores_string_literal("request", 7)));
            previous = text;
            assert(ores_string_region_scratch_end());
        }
    }
    ores_string_test_set_scratch_generation(5);
    assert(ores_string_region_scratch_begin());
    int64_t stale = ores_string_literal("old", 3);
    assert(ores_string_region_scratch_end());
    ores_string_test_set_scratch_generation(5 + (UINT64_C(1) << 32));
    assert(ores_string_region_scratch_begin());
    int64_t current = ores_string_literal("new", 3);
    assert(current != stale && ores_string_region_is_healthy());
    assert(!ores_string_equal(stale, current));
    assert(!ores_string_region_is_healthy());
    assert(!ores_string_region_scratch_end());
    assert(ores_string_region_end() == 1);
    /* The last generation is refused, never wrapped to a used one. */
    assert(ores_string_region_begin(0) == 0);
    ores_string_test_set_scratch_generation((UINT64_C(1) << 46) - 2);
    assert(ores_string_region_scratch_begin());
    assert(ores_string_literal("last", 4) > 0);
    assert(ores_string_region_scratch_end());
    assert(!ores_string_region_scratch_begin());
    assert(!ores_string_region_scratch_begin());
    assert(ores_string_region_end() == 0);
    ores_string_test_set_scratch_generation(1);
}

int main(void) {
    check_wide_generations();
    check_detached_region();
    check_root_scratch();
    check_interleaved_scratch();
    for (unsigned iteration = 0; iteration != 1000; ++iteration) {
        assert(ores_string_region_begin(0) == 0);
        assert(ores_string_region_begin(0) == 1); /* cannot overwrite live owners */
        int64_t a = ores_string_literal("a\0b", 3);
        int64_t b = ores_string_literal("c", 1);
        assert(a > 0 && b > a);
        int64_t joined = ores_string_concat(a, b);
        assert(joined > b);
        int64_t expected_joined = ores_string_literal("a\0bc", 4);
        assert(expected_joined > joined && ores_string_equal(joined, expected_joined) == 1);
        int64_t same = ores_string_literal("a\0b", 3);
        assert(same != a && ores_string_equal(a, same) == 1);
        assert(ores_string_equal(a, b) == 0);
        assert(ores_string_equal(a, ores_string_literal("a", 1)) == 0);
        assert(ores_string_equal(ores_string_literal(NULL, 0), ores_string_literal("", 0)) == 1);
        assert(ores_string_region_end() == 0);
        assert(ores_string_region_end() == 1);
    }
    assert(ores_string_region_begin(0) == 0);
    assert(ores_string_equal(0, ores_string_literal("", 0)) == 0);
    assert(ores_string_region_end() == 1); /* invalid handles cannot forge equality */
    assert(ores_string_region_begin(0) == 0);
    assert(ores_string_concat(-1, 1) == 0);
    assert(ores_string_region_end() == 1);
    assert(ores_string_region_begin(0) == 0);
    /* Oversized borrowed data is rejected before accessing any payload. */
    assert(ores_string_literal("", 64 * 1024 * 1024 + 1) == 0);
    assert(ores_string_region_end() == 1);
    assert(ores_string_region_begin(0) == 0);
    for (unsigned i = 0; i != 65536; ++i) assert(ores_string_literal("", 0) > 0);
    assert(ores_string_literal("", 0) == 0);
    assert(ores_string_region_end() == 1);
    assert(ores_string_region_begin(0) == 0);
    assert(ores_string_region_end() == 0); /* failures do not poison next root */

    assert(ores_string_region_begin(0) == 0);
    // One count per Unicode scalar, including NUL, combining marks and noncharacters.
    const char scalar_text[] = "A\0\xc3\xa9" "e\xcc\x81\xf0\x9f\x98\x80\xef\xb7\x90";
    assert(ores_string_scalar_length(ores_string_literal(scalar_text, sizeof scalar_text - 1)) == 7);
    assert(ores_string_scalar_length(ores_string_literal("", 0)) == 0);
    assert(ores_string_region_end() == 0);
    const char* invalid_utf8[] = {"\xc0\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xe2\x82", "\x80"};
    for (size_t i = 0; i < sizeof invalid_utf8 / sizeof invalid_utf8[0]; ++i) {
        assert(ores_string_region_begin(0) == 0);
        int64_t malformed = ores_string_literal(invalid_utf8[i], (int64_t)strlen(invalid_utf8[i]));
        assert(ores_string_scalar_length(malformed) == 0);
        assert(ores_string_region_end() == 1);
    }
    assert(ores_string_region_begin(0) == 0);
    assert(ores_string_scalar_length(0) == 0);
    assert(ores_string_region_end() == 1);

    assert(ores_string_region_begin(0) == 0);
    int64_t original = ores_string_literal("a\0&&a\0", 6);
    int64_t nul = ores_string_literal("\0", 1);
    int64_t replacement = ores_string_literal("\xef\xbf\xbd", 3);
    int64_t amp = ores_string_literal("&", 1);
    int64_t entity = ores_string_literal("&amp;", 5);
    int64_t escaped = ores_string_replace_literal(original, nul, replacement);
    escaped = ores_string_replace_literal(escaped, amp, entity);
    const char expected[] = "a\xef\xbf\xbd&amp;&amp;a\xef\xbf\xbd";
    assert(ores_string_equal(escaped, ores_string_literal(expected, sizeof expected - 1)) == 1);
    int64_t absent = ores_string_literal("z", 1);
    assert(ores_string_replace_literal(escaped, absent, entity) == escaped);
    int64_t empty = ores_string_literal("", 0);
    int64_t twice = ores_string_literal("aaaaa", 5);
    int64_t pair = ores_string_literal("aa", 2);
    int64_t shortened = ores_string_replace_literal(twice, pair, empty);
    assert(ores_string_equal(shortened, ores_string_literal("a", 1)) == 1);
    assert(ores_string_replace_literal(escaped, empty, entity) == 0);
    assert(ores_string_region_end() == 1);
    assert(ores_string_region_begin(0) == 0);
    assert(ores_string_region_end() == 0);
    assert(ores_string_region_begin(0) == 0);
    {
        int64_t source = ores_string_literal("aaa\0é", sizeof("aaa\0é") - 1);
        int64_t needle = ores_string_literal("aa", 2);
        int64_t replacement = ores_string_literal("aaa", 3);
        int64_t expected = ores_string_literal("aaaa\0é", sizeof("aaaa\0é") - 1);
        int64_t replaced = ores_string_replace_literal(source, needle, replacement);
        assert(replaced > 0 && ores_string_equal(replaced, expected) == 1);
        int64_t nul = ores_string_literal("\0", 1);
        int64_t empty = ores_string_literal(NULL, 0);
        expected = ores_string_literal("aaaaé", sizeof("aaaaé") - 1);
        assert(ores_string_equal(ores_string_replace_literal(replaced, nul, empty), expected) == 1);
        assert(ores_string_replace_literal(empty, needle, replacement) == empty);
        assert(ores_string_replace_literal(source, empty, replacement) == 0);
        assert(ores_string_region_end() == 1);

        assert(ores_string_region_begin(0) == 0);
        char repeat[8192];
        memset(repeat, 'a', sizeof repeat);
        source = ores_string_literal(repeat, sizeof repeat);
        needle = ores_string_literal("a", 1);
        assert(ores_string_replace_literal(source, needle, source) == 0);
        assert(ores_string_region_end() == 1); /* expanded result exceeds remaining bytes */
    }

    int saved = dup(STDOUT_FILENO);
    assert(saved >= 0);
    int output[2];
    assert(pipe(output) == 0);
    assert(dup2(output[1], STDOUT_FILENO) == STDOUT_FILENO);
    close(output[1]);
    for (unsigned i = 0; i != 500; ++i) {
        assert(ores_string_region_begin(1) == 0);
        int64_t last = ores_string_literal("z", 1);
        assert(ores_string_print(last, 0) == 0);
        assert(ores_string_region_end() == 0);
    }
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    char bytes[512];
    size_t received = 0;
    ssize_t count;
    while ((count = read(output[0], bytes, sizeof bytes)) > 0) {
        for (ssize_t i = 0; i != count; ++i) assert(bytes[i] == 'z');
        received += (size_t)count;
    }
    assert(count == 0 && received == 500); /* final output survives immediate end */
    close(output[0]);

    assert(pipe(output) == 0);
    assert(dup2(output[1], STDOUT_FILENO) == STDOUT_FILENO);
    close(output[1]); close(output[0]); /* broken output is failure, not SIGPIPE death */
    assert(ores_string_region_begin(1) == 0);
    assert(ores_string_print(ores_string_literal("closed", 6), 0) == 0);
    assert(ores_string_region_end() == 1);
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);

    /* Backpressure is bounded and nonblocking on the guest publication path.
     * A large record fills the undrained pipe quickly; once the 1024-slot
     * publication ring is full, ores_string_print must reject rather than wait. */
    assert(pipe(output) == 0);
    assert(dup2(output[1], STDOUT_FILENO) == STDOUT_FILENO);
    close(output[1]);
    assert(ores_string_region_begin(1) == 0);
    char *payload = malloc(65536);
    assert(payload != NULL);
    memset(payload, 'q', 65536);
    int64_t flood = ores_string_literal(payload, 65536);
    assert(flood > 0);
    int bounded_rejection = 0;
    for (unsigned i = 0; i != 4096; ++i) {
        if (ores_string_print(flood, 0) != 0) {
            bounded_rejection = 1;
            break;
        }
    }
    assert(bounded_rejection);
    close(output[0]);
    assert(ores_string_region_end() == 1);
    free(payload);
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);

    char path[] = "native-string-regular-output.XXXXXX";
    int file = mkstemp(path);
    assert(file >= 0);
    assert(unlink(path) == 0);
    assert(dup2(file, STDOUT_FILENO) == STDOUT_FILENO);
    close(file);
    assert(ores_string_region_begin(1) == 1); /* strict NIO: no regular-file fallback */
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    close(saved);
    return 0;
}
