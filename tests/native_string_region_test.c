#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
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

static int text_is(int64_t handle, const char* text) {
    const int64_t other = ores_string_literal(text, (int64_t)strlen(text));
    return ores_string_equal(handle, other) == 1;
}
/* Rounds of a loop: far more strings than a region holds at a time. */
static void check_rounds(void) {
    assert(ores_string_region_mark() == -1);
    assert(!ores_string_region_release(0, NULL, 0));
    assert(ores_string_region_begin(0) == 0);
    const int64_t older = ores_string_from_i64(42);
    const int64_t mark = ores_string_region_mark();
    assert(!ores_string_region_release(mark, NULL, 0));
    int64_t kept[] = {older, older, older, older};
    for (int64_t i = 0; i < 200000; ++i) {
        const int64_t number = ores_string_from_i64(i);
        kept[0] = ores_string_concat(number, kept[1]);      /* above the older kept one */
        kept[1] = number;
        kept[2] = kept[0];                                  /* the same string twice */
        assert(ores_string_region_release(mark, kept, 4));
        assert(ores_string_region_mark() == mark + 2);      /* two strings stay */
    }
    assert(kept[0] == kept[2] && kept[0] != kept[1] && kept[3] == older);
    assert(text_is(kept[0], "199999199998") && text_is(kept[1], "199999") && text_is(older, "42"));

    /* A kept span owns its bytes before the string it is part of goes. */
    const int64_t whole = ores_string_concat(kept[1], kept[1]);
    const char* data = NULL;
    size_t size = 0;
    assert(ores_string_region_view(whole, &data, &size));
    int64_t part = ores_string_literal(data + 4, 4);
    assert(ores_string_region_release(mark, &part, 1) && text_is(part, "9919"));

    /* A mark from outside a scratch turn frees nothing inside it, and back. */
    const int64_t outside = ores_string_region_mark();
    assert(ores_string_region_scratch_begin());
    const int64_t inside = ores_string_region_mark();
    const int64_t value = ores_string_from_i64(7);
    assert(!ores_string_region_release(outside, NULL, 0) && text_is(value, "7"));
    assert(ores_string_region_release(inside, NULL, 0));
    assert(ores_string_region_scratch_end());
    (void)ores_string_from_i64(8);
    assert(!ores_string_region_release(inside, NULL, 0) && ores_string_region_release(outside, NULL, 0));
    assert(ores_string_region_end() == 0);

    /* A handle from a round that ended fails closed. */
    assert(ores_string_region_begin(0) == 0);
    const int64_t start = ores_string_region_mark(), gone = ores_string_from_i64(1);
    assert(ores_string_region_release(start, NULL, 0));
    (void)ores_string_scalar_length(gone);
    assert(ores_string_region_end() == 1);
}
/* The same with output: printed text may still be waiting for the writer, and
 * a shared literal keeps its slot, however late its first use. */
static void print_rounds(void) {
    enum { ROUNDS = 70000, LARGE = 9000 };
    static char large[LARGE];
    memset(large, 'x', sizeof large);
    const int64_t older = ores_string_from_i64(42);
    const int64_t mark = ores_string_region_mark();
    int64_t kept[2] = {0, 0}, late = 0;
    for (int64_t i = 0; i < ROUNDS; ++i) {
        const int64_t number = ores_string_from_i64(i);
        const int64_t line = ores_string_concat(number, ores_string_static_literal(";", 1));
        assert(ores_string_print(line, 0) == 0);
        if (i % 1000 == 0) { /* too large to copy, and its bytes change at once */
            large[0] = (char)('a' + i / 1000 % 26);
            assert(ores_string_print(ores_string_region_owned_copy(large, LARGE), 1) == 0);
        }
        if (i == 60000) kept[0] = ores_string_static_literal("late", 4);
        kept[1] = line;
        assert(ores_string_region_release(mark, kept, 2));
        if (i == 60000) late = kept[0];
        /* One kept line and one or two literals stay. */
        assert(ores_string_region_mark() == mark + (i < 60000 ? 2 : 3));
    }
    assert(late && kept[0] == ores_string_static_literal("late", 4));
    assert(text_is(kept[0], "late") && text_is(kept[1], "69999;") && text_is(older, "42"));
}
static void check_rounds_with_output(void) {
    int output[2];
    const int saved = dup(STDOUT_FILENO);
    assert(saved >= 0 && pipe(output) == 0);
    fflush(NULL);
    const pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(dup2(output[1], STDOUT_FILENO) == STDOUT_FILENO);
        close(output[0]); close(output[1]);
        assert(ores_string_region_begin(1) == 0);
        print_rounds();
        _exit((int)ores_string_region_end());
    }
    close(output[1]);
    FILE* in = fdopen(output[0], "r");
    assert(in);
    for (int i = 0; i != 70000; ++i) {
        int number = -1;
        assert(fscanf(in, "%d;", &number) == 1 && number == i);
        if (i % 1000) continue;
        assert(fgetc(in) == 'a' + i / 1000 % 26);
        for (int at = 1; at != 9000; ++at) assert(fgetc(in) == 'x');
        assert(fgetc(in) == '\n');
    }
    assert(fgetc(in) == EOF);
    fclose(in);
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(saved);
}
/* A full region stops a compiled program with a message, after its output. */
static void check_full_guest_stops(void) {
    for (int large = 0; large != 2; ++large) {
        int output[2];
        assert(pipe(output) == 0);
        fflush(NULL);
        const pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            const struct rlimit no_core = {0, 0};
            (void)setrlimit(RLIMIT_CORE, &no_core);
            (void)signal(SIGABRT, SIG_DFL);
            assert(dup2(output[1], STDOUT_FILENO) == STDOUT_FILENO && dup2(output[1], STDERR_FILENO) == STDERR_FILENO);
            close(output[0]); close(output[1]);
            if (ores_string_region_begin_guest(1)) _exit(3);
            (void)ores_string_print(ores_string_literal("before", 6), 1);
            int64_t text = ores_string_literal("0123456789abcdef", 16);
            for (int i = 0; i != 70000; ++i) text = large ? ores_string_concat(text, text) : ores_string_from_i64(i);
            _exit(4);
        }
        close(output[1]);
        char text[256] = {0};
        size_t size = 0;
        for (ssize_t got; (got = read(output[0], text + size, sizeof text - 1 - size)) > 0;) size += (size_t)got;
        close(output[0]);
        int status = 0;
        assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
        assert(!strcmp(text, large ? "before\natto: stopped: more than 64 MiB of text in memory\n"
                                   : "before\natto: stopped: more than 65536 strings in memory\n"));
    }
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

enum { MANY = 20000 };

static double seconds(void) {
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

/* Reads slowly at first, so the producer must meet a full queue. */
static void* slow_reader(void* raw) {
    const int fd = *(int*)raw;
    char bytes[4096];
    size_t* received = calloc(1, sizeof *received);
    assert(received);
    ssize_t count;
    for (int i = 0; (count = read(fd, bytes, i < 20 ? 16 : sizeof bytes)) > 0; ++i) {
        for (ssize_t at = 0; at != count; ++at)
            assert(bytes[at] == "0123456\n"[(*received + (size_t)at) % 8]);
        *received += (size_t)count;
        if (i < 20) assert(nanosleep(&(struct timespec){0, 10 * 1000 * 1000}, NULL) == 0);
    }
    assert(count == 0);
    return received;
}

/* Far more records than the queue holds. None may be refused or lost. */
static void print_many(int fd) {
    const int64_t mask = fd == STDOUT_FILENO ? 1 : 2;
    assert(ores_string_region_begin_outputs(mask) == 0);
    const int64_t line = ores_string_literal("0123456", 7);
    for (int i = 0; i != MANY; ++i)
        assert((mask == 1 ? ores_string_print(line, 1) : ores_string_print_error(line, 1)) == 0);
    assert(ores_string_region_end() == 0);
}

static void check_full_queue_waits(void) {
    for (int fd = STDOUT_FILENO; fd <= STDERR_FILENO; ++fd) {
        const int saved = dup(fd);
        int output[2];
        pthread_t reader;
        void* received;
        assert(saved >= 0 && pipe(output) == 0);
        assert(dup2(output[1], fd) == fd);
        close(output[1]);
        assert(pthread_create(&reader, NULL, slow_reader, &output[0]) == 0);
        print_many(fd);
        assert(dup2(saved, fd) == fd); /* the reader now sees end of file */
        assert(pthread_join(reader, &received) == 0);
        assert(*(size_t*)received == (size_t)MANY * 8);
        free(received);
        close(output[0]);

        char path[] = "native-string-many-output.XXXXXX";
        const int file = mkstemp(path);
        assert(file >= 0 && unlink(path) == 0 && dup2(file, fd) == fd);
        print_many(fd);
        assert(lseek(file, 0, SEEK_END) == (off_t)MANY * 8);
        close(file);

        const int null = open("/dev/null", O_WRONLY);
        assert(null >= 0 && dup2(null, fd) == fd);
        close(null);
        print_many(fd);
        assert(dup2(saved, fd) == fd);
        close(saved);
    }
}

/* A reader that keeps the pipe open but never reads cannot park main forever:
 * the writer's five-second stall limit fails the run and ends the wait. */
static void check_stuck_reader_times_out(void) {
    enum { SIZE = 65536 };
    const int saved = dup(STDOUT_FILENO);
    int output[2];
    assert(saved >= 0 && pipe(output) == 0);
    assert(dup2(output[1], STDOUT_FILENO) == STDOUT_FILENO);
    close(output[1]);
    char* payload = malloc(SIZE);
    assert(payload);
    memset(payload, 'q', SIZE);
    assert(ores_string_region_begin(1) == 0);
    const int64_t flood = ores_string_literal(payload, SIZE);
    const double start = seconds();
    int accepted = 0;
    while (accepted != 4096 && ores_string_print(flood, 0) == 0) ++accepted;
    const double waited = seconds() - start;
    assert(accepted >= 1024 && accepted != 4096);
    assert(waited > 4 && waited < 15);
    assert(ores_string_print(flood, 0) == 1); /* later prints do not wait again */
    assert(ores_string_region_end() == 1);
    assert(seconds() - start < waited + 4);
    close(output[0]);
    free(payload);
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    close(saved);
}

/* Static literals share one slot in a region with output, and only there. */
static void check_static_literals(void) {
    static const char bytes[300] = "shared text";
    assert(ores_string_region_begin(1) == 0);
    const int64_t first = ores_string_static_literal(bytes, 11);
    const int64_t shorter = ores_string_static_literal(bytes, 6);
    assert(first > 0 && shorter > 0 && shorter != first);
    int64_t handles[300];
    for (int i = 0; i != 300; ++i) /* makes the table grow */
        assert((handles[i] = ores_string_static_literal(bytes + i, 0)) > shorter);
    for (int round = 0; round != 1000; ++round)
        for (int i = 0; i != 300; ++i)
            assert(ores_string_static_literal(bytes + i, 0) == handles[i]);
    assert(!ores_string_region_own_spans()); /* copying the bytes would end the sharing */
    assert(ores_string_static_literal(bytes, 11) == first);
    assert(ores_string_static_literal(bytes, 6) == shorter);
    assert(ores_string_equal(first, ores_string_literal("shared text", 11)) == 1);
    assert(ores_string_equal(shorter, ores_string_literal("shared", 6)) == 1);
    /* Ordinary literals may borrow reused buffers, so they are never shared. */
    char reused[] = "a";
    const int64_t before = ores_string_literal(reused, 1);
    assert(ores_string_literal(reused, 1) != before);
    assert(ores_string_region_end() == 0);

    assert(ores_string_region_begin(0) == 0);
    const int64_t actor = ores_string_static_literal(bytes, 11);
    assert(ores_string_static_literal(bytes, 11) != actor);
    assert(ores_string_static_literal(NULL, 1) == 0);
    assert(ores_string_region_end() == 1);
}

enum { UNSLOTTED = 80000 };

/* Prints five lines per round, far past the 65,536-string limit, and checks
 * that guest strings made before and after them stay valid. */
static void print_unslotted(void) {
    assert(ores_string_region_begin(1) == 0);
    const int64_t kept = ores_string_concat(ores_string_literal("ke", 2), ores_string_literal("pt", 2));
    const int64_t label = ores_string_static_literal("n=", 2);
    for (int64_t i = 0; i != UNSLOTTED; ++i) {
        const int64_t values[] = {label, -i, i % 2};
        assert(ores_string_print_i64(i, 1) == 0);
        assert(ores_string_print_bool(i % 2, 1) == 0);
        assert(ores_string_print(ores_string_static_literal("text", 4), 1) == 0);
        assert(ores_string_print_values(values, 1 << 2 | 2 << 4, 3, 1, 1) == 0);
        assert(ores_string_print_record(&label, 1, 0, 1) == 0);
    }
    assert(ores_string_print_i64(INT64_MIN, 0) == 0);
    /* No slot was used above: ke, pt, kept, "n=" and "text" are the only five. */
    assert(ores_string_literal("", 0) == 6);
    assert(ores_string_print(kept, 1) == 0);
    assert(ores_string_region_end() == 0);
}

static void* unslotted_reader(void* raw) {
    FILE* in = fdopen(*(int*)raw, "r");
    char line[128], expected[128];
    assert(in);
    for (int i = 0; i != UNSLOTTED; ++i) {
        assert(snprintf(expected, sizeof expected, "%d\n", i) > 0);
        assert(fgets(line, sizeof line, in) && strcmp(line, expected) == 0);
        assert(fgets(line, sizeof line, in) && strcmp(line, i % 2 ? "true\n" : "false\n") == 0);
        assert(fgets(line, sizeof line, in) && strcmp(line, "text\n") == 0);
        assert(snprintf(expected, sizeof expected, "n= %d %s\n", -i, i % 2 ? "true" : "false") > 0);
        assert(fgets(line, sizeof line, in) && strcmp(line, expected) == 0);
        assert(fgets(line, sizeof line, in) && strcmp(line, "n=\n") == 0);
    }
    assert(fgets(line, sizeof line, in) && strcmp(line, "-9223372036854775808kept\n") == 0);
    assert(!fgets(line, sizeof line, in) && feof(in));
    assert(fclose(in) == 0);
    return NULL;
}

static void check_printed_text_takes_no_slot(void) {
    enum { BIG = 65535 };
    const int saved = dup(STDOUT_FILENO);
    int output[2];
    pthread_t reader;
    assert(saved >= 0 && pipe(output) == 0);
    assert(dup2(output[1], STDOUT_FILENO) == STDOUT_FILENO);
    close(output[1]);
    assert(pthread_create(&reader, NULL, unslotted_reader, &output[0]) == 0);
    print_unslotted();
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    assert(pthread_join(reader, NULL) == 0);

    char path[] = "native-string-unslotted.XXXXXX";
    int file = mkstemp(path);
    assert(file >= 0 && unlink(path) == 0 && dup2(file, STDOUT_FILENO) == STDOUT_FILENO);
    print_unslotted();
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    assert(lseek(file, 0, SEEK_SET) == 0);
    (void)unslotted_reader(&file);

    const int null = open("/dev/null", O_WRONLY);
    assert(null >= 0 && dup2(null, STDOUT_FILENO) == STDOUT_FILENO);
    close(null);
    print_unslotted();
    /* 128 MiB of records passes the 64 MiB budget for guest strings. */
    char* payload = malloc(BIG);
    assert(payload);
    memset(payload, 'r', BIG);
    assert(ores_string_region_begin(1) == 0);
    int64_t big = ores_string_literal(payload, BIG);
    for (int i = 0; i != 2048; ++i) assert(ores_string_print_values(&big, 0, 1, 0, 1) == 0);
    assert(ores_string_region_end() == 0);
    /* Malformed operands fail the run and print nothing. */
    assert(ores_string_region_begin(1) == 0);
    assert(ores_string_print_values(&big, 3, 1, 0, 1) == 1);
    assert(ores_string_region_end() == 1);
    assert(ores_string_region_begin(0) == 0);
    assert(ores_string_print_i64(1, 1) == 1); /* a region without output */
    assert(ores_string_region_end() == 1);

    /* The reader leaves while records are queued; none of them may leak. */
    assert(pipe(output) == 0 && dup2(output[1], STDOUT_FILENO) == STDOUT_FILENO);
    close(output[1]);
    assert(ores_string_region_begin(1) == 0);
    big = ores_string_literal(payload, BIG);
    for (int i = 0; i != 100; ++i) assert(ores_string_print_values(&big, 0, 1, 0, 1) == 0);
    close(output[0]);
    assert(ores_string_region_end() == 1);
    free(payload);
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    close(saved);
}

int main(void) {
    check_wide_generations();
    check_static_literals();
    check_detached_region();
    check_root_scratch();
    check_rounds();
    check_rounds_with_output();
    check_full_guest_stops();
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

    check_full_queue_waits();
    check_printed_text_takes_no_slot();
    check_stuck_reader_times_out();

    char path[] = "native-string-regular-output.XXXXXX";
    int file = mkstemp(path);
    assert(file >= 0);
    assert(unlink(path) == 0);
    assert(dup2(file, STDOUT_FILENO) == STDOUT_FILENO);
    close(file);
    for (int i = 0; i != 2; ++i) { /* a second root appends after the first */
        assert(ores_string_region_begin(1) == 0);
        assert(ores_string_print(ores_string_literal("file", 4), 1) == 0);
        assert(ores_string_region_end() == 0);
    }
    assert(!(fcntl(STDOUT_FILENO, F_GETFL) & O_NONBLOCK));
    assert(pread(STDOUT_FILENO, bytes, sizeof bytes, 0) == 10);
    assert(memcmp(bytes, "file\nfile\n", 10) == 0);

    int null = open("/dev/null", O_WRONLY);
    assert(null >= 0 && dup2(null, STDOUT_FILENO) == STDOUT_FILENO);
    close(null);
    assert(ores_string_region_begin(1) == 0);
    assert(ores_string_print(ores_string_literal("null", 4), 1) == 0);
    assert(ores_string_region_end() == 0);

    /* A descriptor that cannot be written is still refused before guest code. */
    null = open("/dev/null", O_RDONLY);
    assert(null >= 0 && dup2(null, STDOUT_FILENO) == STDOUT_FILENO);
    close(null);
    assert(ores_string_region_begin(1) == 1);
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    close(saved);
    return 0;
}
