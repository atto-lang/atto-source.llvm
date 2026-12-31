/* Synchronous guest-call lifetime, deterministic destruction, no tracing GC.
 * Handles are typed compiler values, not guest integers or native pointers.
 * Actor/continuation transfer is intentionally not part of this ABI yet.
 */
#define _POSIX_C_SOURCE 200809L
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1
#endif
#include "NativeStringRegion.h"
#include "NativeStringRegionInternal.h"
#include "NativeRegionHandle.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { STRING_LIMIT = 65536, BYTE_LIMIT = 64 * 1024 * 1024, OUTPUT_SLOTS = 1024 };
_Static_assert(STRING_LIMIT <= ORES_REGION_SLOT_MASK, "string slots must fit the handle");
typedef struct { const char *data; size_t size; char *owned; } String;
typedef struct { String value; int newline; } Output;
typedef struct {
    int active, fd, original_flags, wake[2];
    pthread_t writer;
    Output output[OUTPUT_SLOTS];
    _Atomic size_t head, tail;
    _Atomic int failed, done;
} OutputLane;
typedef struct {
    String *strings;
    size_t count, capacity, bytes;
    size_t scratch_start, scratch_bytes;
    uint64_t scratch_generation;
    int scratch_active;
    uint64_t identity;
    int active, mask, diagnostic_lane;
    OutputLane lanes[2];
    _Atomic int failed;
} Region;
static _Thread_local Region region;
static _Atomic uint64_t next_region_identity = 1;
struct OresDetachedStringRegion {
    String* strings;
    size_t count, capacity, bytes;
    size_t scratch_start, scratch_bytes;
    uint64_t scratch_generation;
    int scratch_active;
    uint64_t identity;
};

static int64_t milliseconds(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}
static int write_ready(OutputLane *r, const char *data, size_t size) {
    const int64_t start = milliseconds();
    if (start < 0) return 0;
    while (size) {
        ssize_t written = write(r->fd, data, size);
        if (written > 0) { data += written; size -= (size_t)written; continue; }
        if (written < 0 && errno == EINTR) continue;
        if (written >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) return 0;
        const int64_t now = milliseconds();
        if (now < 0 || now - start >= 5000) return 0;
        struct pollfd descriptor = {r->fd, POLLOUT, 0};
        int result = poll(&descriptor, 1, 100);
        if (result < 0 && errno != EINTR) return 0;
        if (result > 0 && (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL))) return 0;
    }
    return 1;
}
static void *output_reactor(void *argument) {
    OutputLane *r = argument;
    sigset_t blocked;
    sigemptyset(&blocked); sigaddset(&blocked, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &blocked, NULL)) { atomic_store(&r->failed, 1); return NULL; }
    for (;;) {
        size_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
        size_t head = atomic_load_explicit(&r->head, memory_order_acquire);
        if (tail != head) {
            Output item = r->output[tail % OUTPUT_SLOTS];
            if (!write_ready(r, item.value.data, item.value.size) ||
                    (item.newline && !write_ready(r, "\n", 1))) {
                atomic_store(&r->failed, 1); return NULL;
            }
            atomic_store_explicit(&r->tail, tail + 1, memory_order_release);
        } else {
            if (atomic_load_explicit(&r->done, memory_order_acquire)) {
                /* Acquire done before the final head read: an earlier empty
                 * snapshot must not discard the producer's final record. */
                if (tail == atomic_load_explicit(&r->head, memory_order_acquire)) return NULL;
                continue;
            }
            struct pollfd descriptor = {r->wake[0], POLLIN, 0};
            if (poll(&descriptor, 1, 100) < 0 && errno != EINTR) {
                atomic_store(&r->failed, 1); return NULL;
            }
            char bytes[64];
            while (read(r->wake[0], bytes, sizeof bytes) > 0) {}
        }
    }
}
static void wake_writer(OutputLane *r) {
    /* Full wake pipe already represents readiness; the queue is authoritative. */
    char byte = 1;
    ssize_t written = write(r->wake[1], &byte, 1);
    if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        atomic_store(&r->failed, 1);
}
static int descriptor_supported(int fd, struct stat *status) {
    if (fstat(fd, status)) return 0;
    if (!S_ISFIFO(status->st_mode) && !S_ISSOCK(status->st_mode) &&
            !(S_ISCHR(status->st_mode) && isatty(fd))) return 0;
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && (flags & O_ACCMODE) != O_RDONLY;
}
static void init_lane(OutputLane *lane) {
    atomic_init(&lane->head, 0); atomic_init(&lane->tail, 0);
    atomic_init(&lane->failed, 0); atomic_init(&lane->done, 0);
    lane->fd = lane->wake[0] = lane->wake[1] = -1;
}
static int start_lane(OutputLane *r, int fd) {
    r->fd = dup(fd);
    if (r->fd < 0) return 0;
    r->original_flags = fcntl(r->fd, F_GETFL);
    if (r->original_flags < 0) { close(r->fd); return 0; }
    if (fcntl(r->fd, F_SETFL, r->original_flags | O_NONBLOCK)) { close(r->fd); return 0; }
#ifdef F_SETNOSIGPIPE
    if (fcntl(r->fd, F_SETNOSIGPIPE, 1)) goto fail;
#endif
    if (pipe(r->wake)) goto fail;
    for (int i = 0; i != 2; ++i) {
        int flags = fcntl(r->wake[i], F_GETFL);
        if (flags < 0 || fcntl(r->wake[i], F_SETFL, flags | O_NONBLOCK)) goto fail;
        if (fcntl(r->wake[i], F_SETFD, FD_CLOEXEC)) goto fail;
    }
    if (fcntl(r->fd, F_SETFD, FD_CLOEXEC)) goto fail;
#ifdef F_SETNOSIGPIPE
    if (fcntl(r->wake[1], F_SETNOSIGPIPE, 1)) goto fail;
#endif
    if (pthread_create(&r->writer, NULL, output_reactor, r)) goto fail;
    r->active = 1;
    return 1;
fail:
    for (int i = 0; i != 2; ++i) if (r->wake[i] >= 0) close(r->wake[i]);
    (void)fcntl(r->fd, F_SETFL, r->original_flags); close(r->fd);
    return 0;
}
static void finish_lanes(Region *r) {
    /* Signal every lane before joining any lane: healthy peers can drain
     * independently of a blocked or failed destination. */
    for (int i = 0; i != 2; ++i) if (r->lanes[i].active) {
        atomic_store_explicit(&r->lanes[i].done, 1, memory_order_release);
        wake_writer(&r->lanes[i]);
    }
    for (int i = 0; i != 2; ++i) if (r->lanes[i].active) {
        OutputLane *lane = &r->lanes[i];
        if (pthread_join(lane->writer, NULL)) abort();
        if (fcntl(lane->fd, F_SETFL, lane->original_flags)) atomic_store(&lane->failed, 1);
        close(lane->fd); close(lane->wake[0]); close(lane->wake[1]); lane->active = 0;
    }
}
int64_t ores_string_region_begin_outputs(int64_t mask) {
    Region *r = &region;
    if (r->active || mask < 0 || mask > 3) return 1;
    memset(r, 0, sizeof *r);
    uint64_t identity = atomic_load_explicit(&next_region_identity, memory_order_relaxed);
    do { if (identity == UINT64_MAX) return 1; }
    while (!atomic_compare_exchange_weak_explicit(&next_region_identity, &identity, identity + 1,
        memory_order_relaxed, memory_order_relaxed));
    r->identity = identity;
    atomic_init(&r->failed, 0);
    for (int i = 0; i != 2; ++i) init_lane(&r->lanes[i]);
    r->mask = (int)mask; r->diagnostic_lane = 1;
    struct stat out_status, err_status;
    /* Validate all requested descriptors before changing either open-file
     * description. No ambient fd3 discovery; regular-file NIO unsupported. */
    if ((mask & 1) && !descriptor_supported(STDOUT_FILENO, &out_status)) return 1;
    if ((mask & 2) && !descriptor_supported(STDERR_FILENO, &err_status)) return 1;
    const int shared = mask == 3 && out_status.st_dev == err_status.st_dev &&
        out_status.st_ino == err_status.st_ino && out_status.st_rdev == err_status.st_rdev;
    if (shared) {
        /* Explicitly aliased physical sink: preserve one FIFO and one flag
         * restoration. stderr is the canonical physical diagnostic sink. */
        r->diagnostic_lane = 0;
        if (!start_lane(&r->lanes[0], STDERR_FILENO)) return 1;
    } else {
        if ((mask & 1) && !start_lane(&r->lanes[0], STDOUT_FILENO)) return 1;
        if ((mask & 2) && !start_lane(&r->lanes[1], STDERR_FILENO)) {
            finish_lanes(r); return 1;
        }
    }
    r->active = 1;
    return 0;
}
/* Keep the legacy stdout-only boolean ABI for older generated guests. */
int64_t ores_string_region_begin(int64_t console) {
    return ores_string_region_begin_outputs(console ? 1 : 0);
}
static int64_t current_handle(const Region* r, size_t slot) {
    const uint64_t generation = r->scratch_active ? r->scratch_generation : 0;
    return ores_region_handle(generation, slot);
}
static int64_t publish(String value) {
    Region *r = &region;
    if (!r->active || atomic_load(&r->failed) || r->count == STRING_LIMIT || value.size > BYTE_LIMIT - r->bytes) goto fail;
    if (r->count == r->capacity) {
        size_t capacity = r->capacity ? r->capacity * 2 : 32;
        String *strings = realloc(r->strings, capacity * sizeof *strings);
        if (!strings) goto fail;
        r->strings = strings; r->capacity = capacity;
    }
    r->strings[r->count++] = value;
    r->bytes += value.size;
    return current_handle(r, r->count);
fail:
    free(value.owned); atomic_store(&r->failed, 1); return 0;
}
static String lookup(int64_t handle) {
    Region *r = &region;
    const uint64_t generation = ores_region_handle_generation(handle);
    const uint32_t slot = ores_region_handle_slot(handle);
    if (!r->active || handle <= 0 || !slot || slot > r->count
            || (generation && (!r->scratch_active || generation != r->scratch_generation || slot <= r->scratch_start))
            || (!generation && r->scratch_active && slot > r->scratch_start)) {
        atomic_store(&r->failed, 1); return (String){NULL, 0, NULL};
    }
    return r->strings[slot - 1];
}
int32_t ores_string_region_is_healthy(void) {
    return region.active && !atomic_load(&region.failed);
}

int64_t ores_string_literal(const char *data, int64_t size) {
    if (size < 0 || (size && !data)) { atomic_store(&region.failed, 1); return 0; }
    return publish((String){data, (size_t)size, NULL});
}
int64_t ores_string_scalar_length(int64_t handle) {
    const String value = lookup(handle);
    if (atomic_load(&region.failed)) return 0;
    const unsigned char* bytes = (const unsigned char*)value.data;
    size_t offset = 0;
    int64_t scalars = 0;
    while (offset < value.size) {
        const unsigned char lead = bytes[offset++];
        ++scalars;
        if (lead < 0x80) continue;
        unsigned rest;
        if (lead >= 0xc2 && lead <= 0xdf) rest = 1;
        else if (lead >= 0xe0 && lead <= 0xef) rest = 2;
        else if (lead >= 0xf0 && lead <= 0xf4) rest = 3;
        else goto invalid;
        if (rest > value.size - offset) goto invalid;
        // Reject non-shortest encodings, surrogates and values beyond U+10FFFF.
        if ((lead == 0xe0 && bytes[offset] < 0xa0) ||
                (lead == 0xed && bytes[offset] > 0x9f) ||
                (lead == 0xf0 && bytes[offset] < 0x90) ||
                (lead == 0xf4 && bytes[offset] > 0x8f)) goto invalid;
        for (unsigned i = 0; i < rest; ++i)
            if ((bytes[offset++] & 0xc0) != 0x80) goto invalid;
    }
    return scalars;
invalid:
    atomic_store(&region.failed, 1);
    return 0;
}
int64_t ores_string_region_owned_copy(const char* data, size_t size) {
    Region* r = &region;
    if (!r->active || (size && !data) || size > BYTE_LIMIT - r->bytes) {
        atomic_store(&r->failed, 1);
        return 0;
    }
    char* bytes = malloc(size ? size : 1);
    if (!bytes) { atomic_store(&r->failed, 1); return 0; }
    if (size) memcpy(bytes, data, size);
    return publish((String){bytes, size, bytes});
}
int64_t ores_string_concat(int64_t left, int64_t right) {
    String a = lookup(left), b = lookup(right);
    if (atomic_load(&region.failed)) return 0;
    if (a.size > BYTE_LIMIT || b.size > BYTE_LIMIT - a.size || a.size + b.size > BYTE_LIMIT - region.bytes) {
        atomic_store(&region.failed, 1); return 0;
    }
    size_t size = a.size + b.size;
    char *bytes = malloc(size ? size : 1);
    if (!bytes) { atomic_store(&region.failed, 1); return 0; }
    if (a.size) memcpy(bytes, a.data, a.size);
    if (b.size) memcpy(bytes + a.size, b.data, b.size);
    return publish((String){bytes, size, bytes});
}
/* Decimal rendering of a signed 64-bit int, as Java prints a long. No libc
 * formatting so INT64_MIN and locale cannot change the bytes. */
int64_t ores_string_from_i64(int64_t value) {
    char digits[20];
    size_t count = 0;
    uint64_t magnitude = value < 0 ? (uint64_t)0 - (uint64_t)value : (uint64_t)value;
    do { digits[count++] = (char)('0' + (int)(magnitude % 10u)); magnitude /= 10u; } while (magnitude);
    size_t size = count + (value < 0);
    char *bytes = malloc(size);
    if (!bytes) { atomic_store(&region.failed, 1); return 0; }
    size_t at = 0;
    if (value < 0) bytes[at++] = '-';
    while (count) bytes[at++] = digits[--count];
    return publish((String){bytes, size, bytes});
}
int64_t ores_string_from_bool(int64_t value) {
    return value ? ores_string_literal("true", 4) : ores_string_literal("false", 5);
}
int64_t ores_string_equal(int64_t left, int64_t right) {
    String a = lookup(left), b = lookup(right);
    if (atomic_load(&region.failed)) return 0;
    return a.size == b.size && (!a.size || memcmp(a.data, b.data, a.size) == 0);
}

int64_t ores_string_starts_with(int64_t text, int64_t prefix) {
    String haystack = lookup(text), needle = lookup(prefix);
    if (atomic_load(&region.failed)) return 0;
    return needle.size <= haystack.size &&
        (!needle.size || memcmp(haystack.data, needle.data, needle.size) == 0);
}

/* needle is nonempty. The match and all subsequent offsets refer only to
 * the original, immutable bytes, so replacements cannot match themselves. */
static const char *next_match(const char *text, size_t length, String needle) {
    if (needle.size > length) return NULL;
#if defined(__linux__) || defined(__APPLE__)
    return memmem(text, length, needle.data, needle.size);
#else
    const size_t last = length - needle.size;
    size_t from = 0;
    while (from <= last) {
        const char *at = memchr(text + from, (unsigned char)needle.data[0], last - from + 1);
        if (!at || memcmp(at, needle.data, needle.size) == 0) return at;
        from = (size_t)(at - text) + 1;
    }
    return NULL;
#endif
}

/* Immutable length-delimited substring predicate, including embedded NUL.
 * No malloc, pointer escape, mutation or implicit zero-terminator semantics.
 * Empty needle matches, mirroring ordinary String contains semantics.
 */
int64_t ores_string_contains_literal(int64_t haystack, int64_t needle) {
    String text = lookup(haystack), pattern = lookup(needle);
    if (atomic_load(&region.failed)) return 0;
    if (pattern.size == 0) return 1;
    return next_match(text.data, text.size, pattern) != NULL;
}

static size_t next_literal(String source, String needle, size_t from) {
    if (from > source.size || needle.size > source.size - from) return SIZE_MAX;
    const size_t last = source.size - needle.size;
    while (from <= last) {
        const char *at = memchr(source.data + from, (unsigned char)needle.data[0], last - from + 1);
        if (!at) return SIZE_MAX;
        size_t found = (size_t)(at - source.data);
        if (needle.size == 1 || memcmp(at, needle.data, needle.size) == 0) return found;
        from = found + 1;
    }
    return SIZE_MAX;
}

/* Replace disjoint original byte spans. The comparison and output budgets
 * are checked before allocation, and replacement bytes are never scanned. */
int64_t ores_string_replace_literal(int64_t source, int64_t needle, int64_t replacement) {
    String text = lookup(source), pattern = lookup(needle), value = lookup(replacement);
    if (atomic_load(&region.failed)) return 0;
    if (!pattern.size) goto fail;
    if (pattern.size > text.size) return source;
    if (pattern.size > BYTE_LIMIT / text.size) goto fail;
    size_t count = 0, cursor = 0;
    for (;;) {
        size_t found = next_literal(text, pattern, cursor);
        if (found == SIZE_MAX) break;
        ++count;
        cursor = found + pattern.size;
    }
    if (!count) return source;
    size_t unchanged = text.size - count * pattern.size;
    size_t remaining = BYTE_LIMIT - region.bytes;
    if (unchanged > remaining || value.size > (remaining - unchanged) / count) goto fail;
    size_t length = unchanged + count * value.size;
    char *bytes = malloc(length ? length : 1);
    if (!bytes) goto fail;
    size_t written = 0;
    cursor = 0;
    for (;;) {
        size_t found = next_literal(text, pattern, cursor);
        if (found == SIZE_MAX) break;
        size_t prefix = found - cursor;
        if (prefix) memcpy(bytes + written, text.data + cursor, prefix);
        written += prefix;
        if (value.size) memcpy(bytes + written, value.data, value.size);
        written += value.size;
        cursor = found + pattern.size;
    }
    if (cursor < text.size) memcpy(bytes + written, text.data + cursor, text.size - cursor);
    return publish((String){bytes, length, bytes});
fail:
    atomic_store(&region.failed, 1);
    return 0;
}
/* Private, immediate-use read-only borrow. Neither pointer nor length
 * is exposed through any guest function signature. No peer thread may call
 * into this invocation-owned String region concurrently.
 */
int ores_string_region_view(int64_t handle, const char **bytes, size_t *length) {
    if (!bytes || !length) abort();
    String value = lookup(handle);
    if (atomic_load(&region.failed)) return 0;
    *bytes = value.data;
    *length = value.size;
    return 1;
}

/* All-or-nothing region admission for split-created String views. The
 * underlying owned allocation is retained by the original source entry
 * until invocation teardown, even if the metadata vector reallocates.
 * Slice records have owned=NULL, therefore never double-free source bytes.
 */
OresStringViewsStatus ores_string_region_publish_views(
        int64_t source, const size_t starts[], const size_t lengths[],
        size_t count, int64_t out_handles[]) {
    if (!starts || !lengths || !out_handles || !count) abort();
    Region *r = &region;
    String base = lookup(source);
    if (atomic_load(&r->failed)) abort();
    if (count > STRING_LIMIT - r->count) return ORES_STRING_VIEWS_LIMIT;
    size_t remaining = BYTE_LIMIT - r->bytes;
    for (size_t i = 0; i < count; ++i) {
        if (starts[i] > base.size || lengths[i] > base.size - starts[i])
            abort(); /* Only trusted splitter code constructs these offsets. */
        if (lengths[i] > remaining) return ORES_STRING_VIEWS_LIMIT;
        remaining -= lengths[i];
    }
    const size_t required = r->count + count;
    if (required > r->capacity) {
        size_t capacity = r->capacity ? r->capacity : 32;
        while (capacity < required) capacity *= 2;
        String *larger = realloc(r->strings, capacity * sizeof *larger);
        if (!larger) return ORES_STRING_VIEWS_NO_MEMORY;
        r->strings = larger;
        r->capacity = capacity;
    }
    /* No allocation or recoverable failure is possible beyond this point. */
    for (size_t i = 0; i < count; ++i) {
        const char *slice = base.data ? base.data + starts[i] : NULL;
        r->strings[r->count] = (String){slice, lengths[i], NULL};
        out_handles[i] = current_handle(r, ++r->count);
        r->bytes += lengths[i];
    }
    return ORES_STRING_VIEWS_OK;
}

static int64_t print_to(int64_t handle, int64_t newline, int diagnostic) {
    Region *r = &region;
    const int required = diagnostic ? 2 : 1;
    if (!r->active || !(r->mask & required) || atomic_load(&r->failed)) {
        atomic_store(&r->failed, 1); return 1;
    }
    OutputLane *lane = &r->lanes[diagnostic ? r->diagnostic_lane : 0];
    if (!lane->active || atomic_load(&lane->failed)) return 1;
    String value = lookup(handle);
    if (atomic_load(&r->failed)) return 1;
    if (diagnostic && ((newline != 0 && newline != 1) ||
            value.size > 65536u - (size_t)newline)) {
        atomic_store(&r->failed, 1); return 1;
    }
    size_t head = atomic_load_explicit(&lane->head, memory_order_relaxed);
    if (head - atomic_load_explicit(&lane->tail, memory_order_acquire) == OUTPUT_SLOTS) {
        atomic_store(&lane->failed, 1); return 1;
    }
    lane->output[head % OUTPUT_SLOTS] = (Output){value, newline != 0};
    atomic_store_explicit(&lane->head, head + 1, memory_order_release);
    wake_writer(lane);
    return 0;
}
int64_t ores_string_print(int64_t handle, int64_t newline) {
    return print_to(handle, newline, 0);
}
int64_t ores_string_print_error(int64_t handle, int64_t newline) {
    return print_to(handle, newline, 1);
}
int64_t ores_string_print_metadata(int64_t handle, int64_t newline) {
    return print_to(handle, newline, 1);
}
/* Render a complete variadic display record before publishing any output.
 * All source operands have already been evaluated by the compiler. Handles
 * are immutable spans retained by this invocation's existing string region. */
int64_t ores_string_print_record(const int64_t *handles, int64_t count, int64_t spaced, int64_t newline) {
    enum { RECORD_LIMIT = 65536, ARG_LIMIT = 32 };
    Region *r = &region;
    if (atomic_load(&r->lanes[0].failed)) return 1;
    if (!r->active || !(r->mask & 1) || !r->lanes[0].active || atomic_load(&r->failed) ||
            count < 0 || count > ARG_LIMIT || (count && !handles) ||
            (spaced != 0 && spaced != 1) || (newline != 0 && newline != 1))
        goto fail;
    String parts[ARG_LIMIT];
    size_t size = (size_t)newline + (spaced && count > 0 ? (size_t)(count - 1) : 0);
    for (int64_t i = 0; i < count; ++i) {
        parts[i] = lookup(handles[i]);
        if (atomic_load(&r->failed) || parts[i].size > RECORD_LIMIT - size)
            goto fail;
        size += parts[i].size;
    }
    if (size == 0) return 0;
    if (size > BYTE_LIMIT - r->bytes || r->count == STRING_LIMIT) goto fail;
    char *bytes = malloc(size);
    if (!bytes) goto fail;
    size_t at = 0;
    for (int64_t i = 0; i < count; ++i) {
        if (spaced && i) bytes[at++] = ' ';
        if (parts[i].size) {
            memcpy(bytes + at, parts[i].data, parts[i].size);
            at += parts[i].size;
        }
    }
    if (newline) bytes[at++] = '\n';
    if (at != size) { free(bytes); goto fail; }
    const int64_t record = publish((String){bytes, size, bytes});
    if (!record) return 1;
    return ores_string_print(record, 0);
fail:
    atomic_store(&r->failed, 1);
    return 1;
}
/* A failed unwrap/expect aborts without reaching region_end, which would
 * otherwise drop output still queued for the writer thread. Drain it first so
 * text printed before the panic is not lost (Java flushes stdout per write). */
void ores_string_panic_flush(void) {
    Region *r = &region;
    if (!r->active) return;
    finish_lanes(r);
}
OresDetachedStringRegion* ores_string_region_detach(size_t max_bytes, size_t max_handles) {
    Region* r = &region;
    if (!r->active || r->mask || atomic_load(&r->failed)
            || r->count > max_handles || r->bytes > max_bytes) return NULL;
    OresDetachedStringRegion* detached = malloc(sizeof *detached);
    if (!detached) return NULL;
    // Literal and substring spans may refer to the previous native stack.
    // Own borrowed spans before that stack retires, preserving handle indices.
    for (size_t i = 0; i < r->count; ++i) {
        String* value = &r->strings[i];
        if (value->owned) continue;
        if (!value->size) { value->data = ""; continue; }
        char* owned = malloc(value->size);
        if (!owned) { free(detached); return NULL; }
        memcpy(owned, value->data, value->size);
        value->data = owned;
        value->owned = owned;
    }
    *detached = (OresDetachedStringRegion){r->strings, r->count, r->capacity, r->bytes,
        r->scratch_start, r->scratch_bytes, r->scratch_generation, r->scratch_active, r->identity};
    r->strings = NULL;
    r->count = r->capacity = r->bytes = 0;
    r->active = 0;
    return detached;
}
int ores_string_region_attach(OresDetachedStringRegion** detached) {
    if (!detached || !*detached || region.active || ores_string_region_begin(0)) return 0;
    OresDetachedStringRegion* value = *detached;
    region.strings = value->strings;
    region.count = value->count;
    region.capacity = value->capacity;
    region.bytes = value->bytes;
    region.scratch_start = value->scratch_start;
    region.scratch_bytes = value->scratch_bytes;
    region.scratch_generation = value->scratch_generation;
    region.scratch_active = value->scratch_active;
    region.identity = value->identity;
    free(value);
    *detached = NULL;
    return 1;
}
void ores_string_region_detached_destroy(OresDetachedStringRegion* detached) {
    if (!detached) return;
    for (size_t i = 0; i < detached->count; ++i) free(detached->strings[i].owned);
    free(detached->strings);
    free(detached);
}

static _Atomic uint64_t next_scratch_generation = 1;
#ifdef ORESLANG_STRING_TEST_GENERATION
void ores_string_test_set_scratch_generation(uint64_t next) { atomic_store(&next_scratch_generation, next); }
#endif
int ores_string_region_scratch_begin(void) {
    Region* r = &region;
    if (!r->active || r->mask || r->scratch_active || atomic_load(&r->failed)) return 0;
    uint64_t generation = atomic_load_explicit(&next_scratch_generation, memory_order_relaxed);
    do {
        if (generation >= ORES_REGION_GENERATION_LIMIT) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&next_scratch_generation, &generation,
                generation + 1, memory_order_relaxed, memory_order_relaxed));
    r->scratch_generation = generation;
    r->scratch_start = r->count;
    r->scratch_bytes = r->bytes;
    r->scratch_active = 1;
    return 1;
}

int ores_string_region_scratch_end(void) {
    Region* r = &region;
    if (!r->active || !r->scratch_active) return 0;
    for (size_t i = r->scratch_start; i < r->count; ++i) {
        free(r->strings[i].owned);
        r->strings[i] = (String){0};
    }
    r->count = r->scratch_start;
    r->bytes = r->scratch_bytes;
    r->scratch_active = 0;
    return !atomic_load(&r->failed);
}

int64_t ores_string_region_end(void) {
    Region *r = &region;
    if (!r->active) return 1;
    finish_lanes(r);
    for (size_t i = 0; i != r->count; ++i) free(r->strings[i].owned);
    free(r->strings); r->strings = NULL; r->active = 0;
    return atomic_load(&r->failed) || atomic_load(&r->lanes[0].failed) ||
        atomic_load(&r->lanes[1].failed) ? 1 : 0;
}

struct OresDetachedStringScratch {
    String* strings;
    size_t count, bytes, root_count, root_bytes;
    uint64_t generation;
    uint64_t root_identity;
};
int ores_string_region_scratch_detach(OresDetachedStringScratch** out) {
    Region* r = &region;
    if (!r->active || !r->scratch_active || r->mask || atomic_load(&r->failed) || !out || *out) return 0;
    OresDetachedStringScratch* scratch = calloc(1, sizeof *scratch);
    if (!scratch) return 0;
    const size_t count = r->count - r->scratch_start;
    if (count && !(scratch->strings = calloc(count, sizeof *scratch->strings))) { free(scratch); return 0; }
    // Borrowed literal/substring spans may point into prior carriers or an
    // exchange whose authority was moved. Own them before publishing a park.
    for (size_t i = r->scratch_start; i < r->count; ++i) {
        String* value = &r->strings[i];
        if (value->owned) continue;
        if (!value->size) { value->data = ""; continue; }
        char* bytes = malloc(value->size);
        if (!bytes) { free(scratch->strings); free(scratch); return 0; }
        memcpy(bytes, value->data, value->size);
        value->data = value->owned = bytes;
    }
    for (size_t i = 0; i < count; ++i) {
        scratch->strings[i] = r->strings[r->scratch_start + i];
        r->strings[r->scratch_start + i] = (String){0};
    }
    scratch->count = count;
    scratch->bytes = r->bytes - r->scratch_bytes;
    scratch->root_count = r->scratch_start;
    scratch->root_bytes = r->scratch_bytes;
    scratch->generation = r->scratch_generation;
    scratch->root_identity = r->identity;
    r->count = r->scratch_start;
    r->bytes = r->scratch_bytes;
    r->scratch_active = 0;
    *out = scratch;
    return 1;
}
int ores_string_region_scratch_attach(OresDetachedStringScratch** in) {
    Region* r = &region;
    if (!r->active || r->scratch_active || r->mask || atomic_load(&r->failed) || !in || !*in) return 0;
    OresDetachedStringScratch* scratch = *in;
    if (scratch->root_identity != r->identity || scratch->root_count != r->count || scratch->root_bytes != r->bytes
            || scratch->count > STRING_LIMIT - r->count || scratch->bytes > BYTE_LIMIT - r->bytes) return 0;
    const size_t total = r->count + scratch->count;
    if (total > r->capacity) {
        String* strings = realloc(r->strings, total * sizeof *strings);
        if (!strings) return 0;
        r->strings = strings;
        r->capacity = total;
    }
    if (scratch->count) memcpy(r->strings + r->count, scratch->strings, scratch->count * sizeof *r->strings);
    r->scratch_start = r->count;
    r->scratch_bytes = r->bytes;
    r->scratch_generation = scratch->generation;
    r->scratch_active = 1;
    r->count += scratch->count;
    r->bytes += scratch->bytes;
    free(scratch->strings); free(scratch);
    *in = NULL;
    return 1;
}
void ores_string_region_scratch_drop(OresDetachedStringScratch* scratch) {
    if (!scratch) return;
    for (size_t i = 0; i < scratch->count; ++i) free(scratch->strings[i].owned);
    free(scratch->strings); free(scratch);
}
