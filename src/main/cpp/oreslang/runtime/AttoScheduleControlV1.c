/* See AttoScheduleControlV1.h. Compiled only into programs under test. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* shm_open, fmemopen */
#endif
#include "AttoScheduleControlV1.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <poll.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MAX_PICKS = 4096, MAX_TRACE = 256 * 1024 * 1024 };
typedef struct { uint64_t step; int64_t lane; } Pick;
static struct {
    int active, trace, random;
    Pick *picks;
    char *text; /* the trace, in a mapped file or in a served block */
    size_t pick_count, next_pick, bytes, room;
    uint64_t seed, step, turns, clock;
    AttoScheduleBlock *block;
    void (*idle)(void *);
    void *idle_context;
} control;
static pthread_mutex_t writing = PTHREAD_MUTEX_INITIALIZER;

static int read_plan(FILE *file) {
    control.picks = calloc(MAX_PICKS, sizeof(*control.picks));
    control.turns = 20000;
    char line[128];
    int ok = control.picks != NULL;
    while (ok && file && fgets(line, sizeof line, file)) {
        Pick pick;
        uint64_t value;
        char rest;
        if (sscanf(line, "pick %" SCNu64 " %" SCNd64 " %c", &pick.step, &pick.lane, &rest) == 2) {
            ok = control.pick_count < MAX_PICKS
                && (!control.pick_count || control.picks[control.pick_count - 1].step < pick.step);
            if (ok) control.picks[control.pick_count++] = pick;
        } else if (sscanf(line, "random %" SCNu64 " %c", &value, &rest) == 1) {
            control.random = 1;
            control.seed = value;
        } else if (sscanf(line, "turns %" SCNu64 " %c", &value, &rest) == 1 && value) {
            control.turns = value;
        } else ok = 0;
    }
    if (file && ferror(file)) ok = 0;
    if (file) fclose(file);
    return ok;
}
/* The mapping is shared with the file, so a run that aborts keeps every record,
 * and a record needs no system call. */
static void grow_trace(size_t room) {
    if (room > MAX_TRACE || ftruncate(control.trace, (off_t)room) != 0) abort();
    if (control.text && munmap(control.text, control.room) != 0) abort();
    control.text = mmap(NULL, room, PROT_READ | PROT_WRITE, MAP_SHARED, control.trace, 0);
    if (control.text == MAP_FAILED) abort();
    control.room = room;
}
/* Cuts off the unused rest. After a crash it stays, as zero bytes. */
static void close_trace(void) {
    if (pthread_mutex_lock(&writing) != 0) abort();
    control.room = 0; /* nothing is recorded after this */
    if (!control.block && ftruncate(control.trace, (off_t)control.bytes) != 0) abort();
    if (pthread_mutex_unlock(&writing) != 0) abort();
}
static void begin(void) {
    /* A fixed start keeps deadlines, and so the trace, the same in every run. */
    control.clock = UINT64_C(1000000000000);
    control.active = 1;
    atto_schedule_record("atto-schedule 1");
}
int atto_schedule_open(const char *plan, const char *trace) {
    if (!plan && !trace) return 1;
    if (control.active || !plan || !trace) return 0;
    FILE *file = fopen(plan, "r");
    if (!file || !read_plan(file)) return 0;
    control.trace = open(trace, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (control.trace < 0) return 0;
    grow_trace(1 << 18);
    if (atexit(close_trace) != 0) return 0;
    begin();
    return 1;
}
/* A pipe with all input in it when the run starts. */
static int filled_pipe(const char *data, size_t size) {
    int ends[2];
    if (pipe(ends) != 0) return -1;
    if (fcntl(ends[1], F_SETFL, O_NONBLOCK) != 0 || (size && write(ends[1], data, size) != (ssize_t)size)) return -1;
    close(ends[1]);
    return ends[0];
}
/* Copies what a run prints until it ends. The rest of a very long output is
 * dropped, but still read, so that the run is not held up. */
static void collect(const int from[2], AttoScheduleBlock *block) {
    static char data[65536];
    struct pollfd ends[2] = { { from[0], POLLIN, 0 }, { from[1], POLLIN, 0 } };
    char *const to[2] = { block->out, block->err };
    uint64_t *const kept[2] = { &block->out_bytes, &block->err_bytes };
    while (ends[0].fd >= 0 || ends[1].fd >= 0) {
        if (poll(ends, 2, -1) < 0 && errno != EINTR) abort();
        for (int i = 0; i < 2; ++i) {
            if (ends[i].fd < 0 || !ends[i].revents) continue;
            const ssize_t count = read(ends[i].fd, data, sizeof data);
            if (count > 0) {
                const size_t left = ATTO_SCHEDULE_OUTPUT - *kept[i], take = (size_t)count < left ? (size_t)count : left;
                memcpy(to[i] + *kept[i], data, take);
                *kept[i] += take;
            } else if (count == 0 || errno != EINTR) {
                close(ends[i].fd);
                ends[i].fd = -1;
            }
        }
    }
}
void atto_schedule_serve(const char *path) {
    const int file = strncmp(path, "shm:", 4) ? open(path, O_RDWR | O_CLOEXEC) : shm_open(path + 4, O_RDWR, 0);
    struct stat info;
    if (file < 0 || fstat(file, &info) != 0 || (size_t)info.st_size < sizeof(AttoScheduleBlock) + 4096) exit(2);
    const size_t size = (size_t)info.st_size;
    AttoScheduleBlock *block = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    if (block == MAP_FAILED) exit(2);
    close(file);
    if (!strncmp(path, "shm:", 4)) shm_unlink(path + 4); /* nobody else needs the name */
    for (;;) {
        char request;
        const ssize_t count = read(0, &request, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count != 1) exit(0);
        if (request != '\n' || block->plan_bytes > sizeof block->plan || block->in_bytes > sizeof block->in) exit(2);
        block->out_bytes = block->err_bytes = block->trace_bytes = 0;
        int out[2], err[2];
        const int in = filled_pipe(block->in, block->in_bytes);
        if (in < 0 || pipe(out) != 0 || pipe(err) != 0) exit(2);
        const pid_t pid = fork();
        if (pid < 0) exit(2);
        if (!pid) {
            if (dup2(in, 0) < 0 || dup2(out[1], 1) < 0 || dup2(err[1], 2) < 0) _exit(2);
            for (int i = 0; i < 2; ++i) { close(out[i]); close(err[i]); }
            close(in);
            if (!read_plan(block->plan_bytes ? fmemopen(block->plan, block->plan_bytes, "r") : NULL)) _exit(2);
            control.block = block;
            control.text = (char *)(block + 1);
            control.room = size - sizeof *block;
            begin();
            return;
        }
        close(in);
        close(out[1]);
        close(err[1]);
        printf("%ld\n", (long)pid);
        fflush(stdout);
        collect((int[]){ out[0], err[0] }, block);
        int status;
        while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) exit(2);
        if (WIFSIGNALED(status)) printf("signal %d\n", WTERMSIG(status));
        else printf("exit %d\n", WEXITSTATUS(status));
        fflush(stdout);
    }
}
int atto_schedule_active(void) { return control.active; }
uint64_t atto_schedule_clock_ns(void) { return __atomic_load_n(&control.clock, __ATOMIC_RELAXED); }
void atto_schedule_clock_advance(uint64_t ns) {
    __atomic_fetch_add(&control.clock, ns, __ATOMIC_RELAXED);
}
void atto_schedule_record(const char *format, ...) {
    char fixed[512], *line = fixed;
    va_list values, again;
    va_start(values, format);
    va_copy(again, values);
    const int length = vsnprintf(fixed, sizeof fixed, format, values);
    va_end(values);
    if (length < 0) abort();
    if ((size_t)length >= sizeof fixed) {
        line = malloc((size_t)length + 1);
        if (!line || vsnprintf(line, (size_t)length + 1, format, again) != length) abort();
    }
    va_end(again);
    line[length] = '\n'; /* over the terminator */
    if (pthread_mutex_lock(&writing) != 0) abort();
    const size_t size = (size_t)length + 1;
    if (control.room) {
        static const char last[] = "F turns\n";
        if (control.block && size > control.room - control.bytes - sizeof last) {
            /* A served run has a fixed room, and is given up like one with too many turns. */
            memcpy(control.text + control.bytes, last, sizeof last - 1);
            control.block->trace_bytes = control.bytes + sizeof last - 1;
            _exit(ATTO_SCHEDULE_EXIT_TURNS);
        }
        while (size > control.room - control.bytes) grow_trace(control.room * 2);
        memcpy(control.text + control.bytes, line, size);
        control.bytes += size;
        if (control.block) control.block->trace_bytes = control.bytes;
    }
    if (pthread_mutex_unlock(&writing) != 0) abort();
    if (line != fixed) free(line);
}
uint64_t atto_schedule_digest(const void *data, size_t bytes) {
    const unsigned char *at = data;
    uint64_t value = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < bytes; ++i) value = (value ^ at[i]) * UINT64_C(1099511628211);
    return value;
}
static uint64_t next_random(void) { /* splitmix64 */
    uint64_t z = control.seed += UINT64_C(0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}
void atto_schedule_give_up(const char *why, int code) {
    atto_schedule_record("F %s", why);
    close_trace();
    _exit(code);
}
size_t atto_schedule_pick(const int64_t *lanes, size_t count, size_t preferred) {
    if (control.step >= control.turns) atto_schedule_give_up("turns", ATTO_SCHEDULE_EXIT_TURNS);
    size_t chosen = preferred;
    if (control.next_pick < control.pick_count && control.picks[control.next_pick].step == control.step) {
        const int64_t wanted = control.picks[control.next_pick++].lane;
        size_t at = 0;
        while (at < count && lanes[at] != wanted) ++at;
        if (at < count) chosen = at;
        else atto_schedule_record("V %" PRIu64 " %" PRId64, control.step, wanted);
    } else if (control.random && count > 1)
        chosen = (size_t)(next_random() % count);
    ++control.step;
    return chosen;
}
void atto_schedule_on_idle(void (*idle)(void *), void *context) {
    control.idle_context = context;
    control.idle = idle;
}
void atto_schedule_idle(void) {
    if (control.idle) control.idle(control.idle_context);
}
#if ATTO_SCHEDULE_CONTROL >= 2
static _Thread_local void (*access_seen)(void *, const void *, int);
static _Thread_local void *access_context;
void atto_schedule_on_access(void (*see)(void *, const void *, int), void *context) {
    access_seen = see;
    access_context = context;
}
void atto_schedule_access(const void *address, int how) {
    if (access_seen) access_seen(access_context, address, how);
}
/* What clang, and orescranelift, call before each load and store. */
#define HOOKS(size)                                                                                            \
    void __sanitizer_cov_load##size(const void *address) { atto_schedule_access(address, ATTO_SCHEDULE_CHECKED); } \
    void __sanitizer_cov_store##size(const void *address) {                                                    \
        atto_schedule_access(address, ATTO_SCHEDULE_WRITE | ATTO_SCHEDULE_CHECKED);                            \
    }
HOOKS(1) HOOKS(2) HOOKS(4) HOOKS(8) HOOKS(16)
#endif
