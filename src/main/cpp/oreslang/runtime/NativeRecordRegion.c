#if !defined(_GNU_SOURCE) && defined(__linux__)
#define _GNU_SOURCE /* pthread_getattr_np */
#endif
#include "NativeRecordRegion.h"
#include "NativeRegionHandle.h"
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__) || defined(__linux__)
#include <pthread.h>
#endif
#if defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if defined(__APPLE__) || defined(__linux__)
/* The sanitizers make the frames of the runtime larger. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define STACK_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define STACK_SANITIZED 1
#endif
#endif
#if defined(STACK_SANITIZED)
#define STACK_RESERVE ((uintptr_t)128 * 1024)
#else
#define STACK_RESERVE ((uintptr_t)64 * 1024)
#endif
/* Finds the lowest address and the size of the calling thread's stack. */
static int stack_bounds(uintptr_t* lowest, uintptr_t* bytes) {
#if defined(__APPLE__)
    const pthread_t self = pthread_self();
    *bytes = (uintptr_t)pthread_get_stacksize_np(self);
    *lowest = (uintptr_t)pthread_get_stackaddr_np(self) - *bytes;
    return 1;
#else
    pthread_attr_t attributes;
    if (pthread_getattr_np(pthread_self(), &attributes) != 0) return 0;
    void* address = NULL;
    size_t size = 0, guard = 0;
    const int known = pthread_attr_getstack(&attributes, &address, &size) == 0
        && pthread_attr_getguardsize(&attributes, &guard) == 0;
    (void)pthread_attr_destroy(&attributes);
    if (!known) return 0;
    *lowest = (uintptr_t)address;
    *bytes = (uintptr_t)size;
#if !defined(__GLIBC__)
    /* musl reports how far the first thread's stack has grown so far, not how
     * far it may grow. */
    if (syscall(SYS_gettid) == (long)getpid()) {
        struct rlimit limit;
        const uintptr_t top = *lowest + *bytes;
        if (getrlimit(RLIMIT_STACK, &limit) != 0) return 0;
        if (limit.rlim_cur == RLIM_INFINITY) return 0;
        *bytes = (uintptr_t)limit.rlim_cur;
        *lowest = top - *bytes;
    }
#endif
    /* Some versions of glibc count the guard pages as part of the stack. */
    if (guard >= *bytes) return 0;
    *lowest += guard;
    *bytes -= guard;
    return 1;
#endif
}
uint64_t atto_native_stack_limit_v1(void) {
    static _Thread_local uint64_t limit;
    static _Thread_local int known;
    if (known) return limit;
    known = 1;
    uintptr_t lowest = 0, bytes = 0;
    const uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    if (!stack_bounds(&lowest, &bytes)) return 0;
    /* Code on a stack of its own is not on the one that the system knows. */
    if (here < lowest || here - lowest > bytes) return 0;
    limit = lowest + (bytes / 4 < STACK_RESERVE ? bytes / 4 : STACK_RESERVE);
    return limit;
}
#else
uint64_t atto_native_stack_limit_v1(void) { return 0; }
#endif

/* Compact region storage. Records used to be a fixed 152-byte struct (16
 * int64 slots whatever the real field count). They are now packed in a bump
 * arena at their exact size: a 16-byte header plus 8 bytes per actual field.
 * A 32-bit offset index maps each logical slot to its record. Records are
 * freed from the top only, by a loop round or when the whole region ends, so a
 * bump arena is the optimal layout. NativeRegionHandle.h defines the handle layout.
 * No payload address ever escapes, and growth only moves the arena, never a
 * logical identity. */
enum { RECORD_LIMIT = 65536, FIELD_LIMIT = 16 };
typedef struct {
    int64_t schema;
    uint32_t count;           /* fields actually stored */
    uint32_t writable_fields; /* bit i: field i writable (FIELD_LIMIT <= 32) */
} RecordHeader;
_Static_assert(sizeof(RecordHeader) == 16, "record header must stay 16 bytes");
_Static_assert(FIELD_LIMIT <= 32, "writable mask must fit 32 bits");
_Static_assert(RECORD_LIMIT <= ORES_REGION_SLOT_MASK, "record slots must fit the handle");
/* Largest possible arena: every record at FIELD_LIMIT fields. */
#define ARENA_LIMIT ((size_t)RECORD_LIMIT * (sizeof(RecordHeader) + FIELD_LIMIT * sizeof(int64_t)))
_Static_assert(ARENA_LIMIT <= UINT32_MAX, "record offsets must fit 32 bits");
enum { INITIAL_INDEX = 32, INITIAL_ARENA = 32 * (16 + 2 * 8) };

typedef struct RecordResource {
    struct RecordResource* next;
    uint32_t slot;
    void* context;
    OresRecordResourceDrop drop;
} RecordResource;

typedef struct {
    const AttoRegionMemoryV1* memory; /* arena and index; NULL: malloc */
    RecordResource* resources; /* LIFO attachment order, including retired tombstones */
    unsigned char* arena;     /* packed records, 8-byte aligned */
    size_t used, arena_capacity;
    uint32_t* index;          /* slot - 1 -> byte offset in arena */
    size_t count, capacity;
    uint64_t generation;
    int active, failed, exclusive;
    int guest;                /* compiled main: no caller looks at failed in time */
} Region;
typedef struct {
    Region storage;
    char* text[FIELD_LIMIT];
    size_t lengths[FIELD_LIMIT];
    uint64_t text_mask;
    size_t text_bytes;
} RetainedRecord;
enum { RETAINED_BYTE_LIMIT = 32 * 1024 * 1024 };
static _Thread_local Region region;
/* The source root holder owns two independent invocation generations.
 * Attaching lends them to exactly one scheduler carrier. The holder is
 * runtime-owned, never guest-addressable, and survives carrier migration. */
struct OresRecordRegionRootHolder {
    _Atomic int attached; /* 0 detached, 1 attached, 2 retiring */
    Region root;
    Region scratch;
    RetainedRecord** retained;
    uint32_t next_free;
    size_t retained_bytes;
};
static _Thread_local OresRecordRegionRootHolder* root_holder;
static _Atomic uint64_t next_generation = 1;

static Region* current_region(void) {
    if (!root_holder) return &region;
    return root_holder->scratch.active ? &root_holder->scratch : &root_holder->root;
}
#ifdef ORESLANG_RECORD_TEST_ALLOC_FAILURE
static _Thread_local int64_t fail_after = -1;
void ores_record_test_fail_after(int64_t attempts) { fail_after = attempts; }
void ores_record_test_set_generation(uint64_t next) { atomic_store(&next_generation, next); }
void ores_record_test_exhaust_generation(void) { ores_record_test_set_generation(ORES_REGION_GENERATION_LIMIT); }
static int allocation_allowed(void) {
    if (fail_after < 0) return 1;
    if (fail_after == 0) return 0;
    --fail_after;
    return 1;
}
#else
static int allocation_allowed(void) { return 1; }
#endif

static uint64_t fresh_generation(void) {
    uint64_t generation = atomic_load_explicit(&next_generation, memory_order_relaxed);
    for (;;) {
        if (generation >= ORES_REGION_GENERATION_LIMIT) return 0;
        if (atomic_compare_exchange_weak_explicit(&next_generation, &generation,
                generation + 1, memory_order_relaxed, memory_order_relaxed)) return generation;
    }
}

static int64_t begin_region(Region* r, const AttoRegionMemoryV1* memory) {
    if (r->active) { r->failed = 1; return 1; }
    uint64_t generation = fresh_generation();
    if (!generation) return 1;
    memset(r, 0, sizeof *r);
    r->memory = memory;
    r->generation = generation;
    r->active = 1;
    return 0;
}

int64_t ores_record_region_begin(void) {
    if (root_holder) { current_region()->failed = 1; return 1; }
    return begin_region(&region, NULL);
}

/* Printed lines may still be queued for the string region's writer thread.
 * NativeStringRegion.c overrides this no-op when it is linked. */
void ores_string_panic_flush(void);
__attribute__((weak)) void ores_string_panic_flush(void) {}

int64_t ores_record_region_begin_guest(void) {
    const int64_t status = ores_record_region_begin();
    if (!status) region.guest = 1;
    return status;
}

/* A compiled program uses the handle without looking at it, and a failed
 * region reads as zeros, so it must not run on. Hosts of other regions check
 * the result of the turn. */
static int64_t refuse_record(Region* r) {
    r->failed = 1;
    if (!r->guest) return 0;
    ores_string_panic_flush();
    if (r->count >= RECORD_LIMIT)
        fprintf(stderr, "atto: stopped: more than %d Option, Result or class values in memory\n", RECORD_LIMIT);
    else
        fputs("atto: stopped: no memory for another Option, Result or class value\n", stderr);
    abort();
}

/* One growth event (one allocation attempt) covers both arrays, so the
 * failure-injection hook counts growth exactly as before. Failure leaves the
 * region unchanged apart from marking it failed. */
static int grow(Region* r, size_t need_bytes) {
    size_t capacity = r->capacity;
    if (r->count == capacity) {
        capacity = capacity ? capacity * 2 : INITIAL_INDEX;
        if (capacity > RECORD_LIMIT) capacity = RECORD_LIMIT;
    }
    size_t arena_capacity = r->arena_capacity;
    if (r->arena_capacity - r->used < need_bytes) {
        arena_capacity = arena_capacity ? arena_capacity * 2 : INITIAL_ARENA;
        while (arena_capacity - r->used < need_bytes) arena_capacity *= 2;
        if (arena_capacity > ARENA_LIMIT) arena_capacity = ARENA_LIMIT;
    }
    if (!allocation_allowed()) return 0;
    if (capacity != r->capacity) {
        uint32_t* index = atto_region_grow(r->memory, r->index, r->count * sizeof(uint32_t), capacity * sizeof(uint32_t));
        if (!index) return 0;
        r->index = index;
        r->capacity = capacity;
    }
    if (arena_capacity != r->arena_capacity) {
        unsigned char* arena = atto_region_grow(r->memory, r->arena, r->used, arena_capacity);
        if (!arena) return 0;
        r->arena = arena;
        r->arena_capacity = arena_capacity;
    }
    return 1;
}

int64_t ores_record_new_mutable(int64_t schema, int64_t fields, const int64_t* values,
                              uint64_t writable_fields) {
    Region* r = current_region();
    if (!r->active || r->failed || schema <= 0 || fields < 0 || fields > FIELD_LIMIT ||
            (fields != 0 && !values) ||
            (fields >= 0 && fields <= FIELD_LIMIT && (writable_fields >> (unsigned)fields) != 0)) {
        r->failed = 1;
        return 0;
    }
    if (r->count >= RECORD_LIMIT) return refuse_record(r);
    const size_t bytes = sizeof(RecordHeader) + (size_t)fields * sizeof(int64_t);
    if ((r->count == r->capacity || r->arena_capacity - r->used < bytes) && !grow(r, bytes))
        return refuse_record(r);
    RecordHeader header = {schema, (uint32_t)fields, (uint32_t)writable_fields};
    memcpy(r->arena + r->used, &header, sizeof header);
    if (fields) memcpy(r->arena + r->used + sizeof header, values, (size_t)fields * sizeof(int64_t));
    /* Publication follows complete initialization. */
    r->index[r->count] = (uint32_t)r->used;
    r->used += bytes;
    ++r->count;
    return ores_region_handle(r->generation, r->count);
}

int64_t ores_record_new(int64_t schema, int64_t fields, const int64_t* values) {
    return ores_record_new_mutable(schema, fields, values, 0);
}

static RetainedRecord* retained_lookup(int64_t handle) {
    const uint32_t slot = ores_region_handle_slot(handle);
    const uint64_t generation = ores_region_handle_generation(handle);
    if (!root_holder || !root_holder->retained || handle <= 0 || !slot || slot > RECORD_LIMIT) return NULL;
    RetainedRecord* record = root_holder->retained[slot - 1];
    return record && record->storage.generation == generation ? record : NULL;
}

/* Validate a handle; on success copy out the header and return the byte offset
 * of field 0. Never returns or caches a pointer: growth may move the arena. */
static int locate(int64_t handle, RecordHeader* header,
                  size_t* fields_at, Region** owner) {
    Region* current = current_region();
    const uint64_t generation = ores_region_handle_generation(handle);
    const uint32_t slot = ores_region_handle_slot(handle);
    Region* r = current;
    /* Persistent records are readable from a request scratch turn. A
     * scratch handle always names its own unique generation; closing or
     * recreating scratch can never resurrect an old capability. */
    if (root_holder && root_holder->scratch.active && generation == root_holder->root.generation)
        r = &root_holder->root;
    RetainedRecord* retained = retained_lookup(handle);
    if (retained && current->active && !current->failed) {
        memcpy(header, retained->storage.arena, sizeof *header);
        *fields_at = sizeof(RecordHeader);
        *owner = &retained->storage;
        return 1;
    }
    if (!current->active || current->failed || !r->active || r->failed ||
            handle <= 0 || generation != r->generation || slot == 0 || slot > r->count) {
        current->failed = 1;
        return 0;
    }
    const size_t at = r->index[slot - 1];
    memcpy(header, r->arena + at, sizeof *header);
    *fields_at = at + sizeof(RecordHeader);
    *owner = r;
    return 1;
}

/* The record, if it belongs to the running region and has this schema. NULL
 * does not say why not: the caller then takes the full path, which also reads
 * other regions and records the failure. A generation is never used twice, so a
 * match cannot be a persistent or a retained record. Use the pointer for this
 * access only, because growth may move the arena. */
static inline unsigned char* own_record(Region* r, int64_t handle, int64_t schema) {
    const uint32_t slot = ores_region_handle_slot(handle);
    if (!r->active || r->failed || handle <= 0 || slot == 0 || slot > r->count ||
            ores_region_handle_generation(handle) != r->generation) return NULL;
    unsigned char* record = r->arena + r->index[slot - 1];
    int64_t found;
    memcpy(&found, record + offsetof(RecordHeader, schema), sizeof found);
    return schema > 0 && found == schema ? record : NULL;
}

static inline uint32_t header_word(const unsigned char* record, size_t at) {
    uint32_t word;
    memcpy(&word, record + at, sizeof word);
    return word;
}

static int lookup(int64_t handle, int64_t schema, RecordHeader* header,
                  size_t* fields_at, Region** owner) {
    if (!locate(handle, header, fields_at, owner)) return 0;
    if (schema <= 0 || header->schema != schema) {
        current_region()->failed = 1;
        return 0;
    }
    return 1;
}

int64_t ores_record_check_shape(int64_t handle, int64_t schema, int64_t fields) {
    if (fields < 0 || fields > FIELD_LIMIT) { current_region()->failed = 1; return 1; }
    RecordHeader header;
    size_t at;
    Region* owner;
    if (!lookup(handle, schema, &header, &at, &owner) || header.count != (uint64_t)fields) {
        current_region()->failed = 1;
        return 1;
    }
    return 0;
}

int64_t ores_record_check(int64_t handle, int64_t schema) {
    if (own_record(current_region(), handle, schema)) return 0;
    RecordHeader header;
    size_t at;
    Region* owner;
    return lookup(handle, schema, &header, &at, &owner) ? 0 : 1;
}

int64_t ores_record_schema(int64_t handle) {
    RecordHeader header;
    size_t at;
    Region* owner;
    return locate(handle, &header, &at, &owner) ? header.schema : 0;
}

int64_t ores_record_set(int64_t handle, int64_t schema, int64_t field, int64_t value) {
    Region* current = current_region();
    unsigned char* own = own_record(current, handle, schema);
    if (own && field >= 0 && (uint64_t)field < header_word(own, offsetof(RecordHeader, count)) &&
            (header_word(own, offsetof(RecordHeader, writable_fields)) & (UINT32_C(1) << (unsigned)field))) {
        memcpy(own + sizeof(RecordHeader) + (size_t)field * sizeof value, &value, sizeof value);
        return 0;
    }
    RecordHeader header;
    size_t at;
    Region* owner;
    if (!lookup(handle, schema, &header, &at, &owner) || owner != current ||
            field < 0 || (uint64_t)field >= header.count ||
            !(header.writable_fields & (UINT32_C(1) << (unsigned)field))) {
        /* The request scratch profile holds only a read view of persistent
         * records. An untyped scalar slot cannot establish that an incoming
         * value is independent of scratch lifetime, so even a root writable
         * field is sealed for the duration of a scratch turn. */
        current->failed = 1;
        return 1;
    }
    memcpy(owner->arena + at + (size_t)field * sizeof(int64_t), &value, sizeof value);
    return 0;
}

int64_t ores_record_set_scalar(int64_t handle, int64_t schema, int64_t field, int64_t value) {
    if (!root_holder || !root_holder->scratch.active || !root_holder->scratch.exclusive)
        return ores_record_set(handle, schema, field, value);
    Region* owner;
    RecordHeader header;
    size_t at;
    if (!lookup(handle, schema, &header, &at, &owner) ||
            (owner != &root_holder->root && owner != &root_holder->scratch) || field < 0 ||
            (uint64_t)field >= header.count || !(header.writable_fields & (UINT32_C(1) << (unsigned)field))) {
        current_region()->failed = 1;
        return 1;
    }
    memcpy(owner->arena + at + (size_t)field * sizeof(int64_t), &value, sizeof value);
    return 0;
}

int64_t ores_record_get(int64_t handle, int64_t schema, int64_t field) {
    int64_t value;
    const unsigned char* own = own_record(current_region(), handle, schema);
    if (own && field >= 0 && (uint64_t)field < header_word(own, offsetof(RecordHeader, count))) {
        memcpy(&value, own + sizeof(RecordHeader) + (size_t)field * sizeof value, sizeof value);
        return value;
    }
    RecordHeader header;
    size_t at;
    Region* owner;
    if (!lookup(handle, schema, &header, &at, &owner)) return 0;
    if (field < 0 || (uint64_t)field >= header.count) {
        current_region()->failed = 1;
        return 0;
    }
    RetainedRecord* retained = retained_lookup(handle);
    if (retained && (retained->text_mask & (UINT64_C(1) << (unsigned)field))) {
        current_region()->failed = 1; /* typed String projection required */
        return 0;
    }
    memcpy(&value, owner->arena + at + (size_t)field * sizeof(int64_t), sizeof value);
    return value;
}

_Static_assert(sizeof(OresRecordField) == 16, "generated code takes the result from two registers");
OresRecordField ores_record_read(int64_t handle, int64_t schema, int64_t fields, int64_t field) {
    OresRecordField read = {0, 0};
    const unsigned char* own = own_record(current_region(), handle, schema);
    if (own) {
        const uint32_t count = header_word(own, offsetof(RecordHeader, count));
        if (field >= 0 && (uint64_t)field < count && (fields < 0 || (uint64_t)fields == count)) {
            memcpy(&read.value, own + sizeof(RecordHeader) + (size_t)field * sizeof read.value, sizeof read.value);
            return read;
        }
    }
    read.status = fields < 0 ? ores_record_check(handle, schema) : ores_record_check_shape(handle, schema, fields);
    if (read.status) return read;
    read.value = ores_record_get(handle, schema, field);
    read.status = current_region()->failed != 0;
    return read;
}

static void erase_bytes(void* data, size_t count) {
    if (!count) return;
    /* The empty asm reads the memory, so the compiler cannot drop the clear. */
    memset(data, 0, count);
    __asm__ __volatile__("" : : "r"(data) : "memory");
}

static void retained_destroy(RetainedRecord* record) {
    if (!record) return;
    for (size_t i = 0; i < FIELD_LIMIT; ++i) {
        erase_bytes(record->text[i], record->lengths[i]);
        atto_region_give(record->storage.memory, record->text[i]);
    }
    erase_bytes(record->storage.arena, record->storage.used);
    atto_region_give(record->storage.memory, record->storage.arena);
    free(record);
}

int32_t ores_record_region_retain_flat(int64_t handle, int64_t schema,
    uint64_t fields, uint64_t text_mask, OresRecordTextView view, int64_t* out) {
    Region* owner;
    RecordHeader header;
    size_t at;
    if (!root_holder || !root_holder->scratch.active || !root_holder->scratch.exclusive ||
            !out || *out || fields > FIELD_LIMIT || (text_mask >> fields) || (text_mask && !view) ||
            !lookup(handle, schema, &header, &at, &owner) || owner != &root_holder->scratch ||
            header.count != fields || header.writable_fields) return 0;
    if (!root_holder->retained) {
        root_holder->retained = calloc(RECORD_LIMIT, sizeof *root_holder->retained);
        if (!root_holder->retained) return 0;
    }
    uint32_t slot = root_holder->next_free;
    size_t searched = 0;
    while (root_holder->retained[slot] && searched++ < RECORD_LIMIT) slot = (slot + 1) % RECORD_LIMIT;
    if (root_holder->retained[slot]) return 0;
    RetainedRecord* retained = calloc(1, sizeof *retained);
    if (!retained) return 0;
    const size_t bytes = sizeof header + (size_t)fields * sizeof(int64_t);
    retained->storage.memory = root_holder->root.memory;
    retained->storage.arena = atto_region_take(retained->storage.memory, bytes);
    if (!retained->storage.arena) { retained_destroy(retained); return 0; }
    retained->storage.used = bytes;
    memcpy(retained->storage.arena, &header, sizeof header);
    memcpy(retained->storage.arena + sizeof header, owner->arena + at, bytes - sizeof header);
    retained->text_mask = text_mask;
    for (uint64_t field = 0; field < fields; ++field) {
        if (!(text_mask & (UINT64_C(1) << field))) continue;
        int64_t text;
        memcpy(&text, owner->arena + at + field * sizeof text, sizeof text);
        const char* source;
        size_t length;
        if (!view(text, &source, &length) || (!source && length) ||
                length > RETAINED_BYTE_LIMIT - root_holder->retained_bytes - retained->text_bytes) {
            retained_destroy(retained);
            return 0;
        }
        retained->text[field] = atto_region_take(retained->storage.memory, length ? length : 1);
        if (!retained->text[field]) { retained_destroy(retained); return 0; }
        if (length) memcpy(retained->text[field], source, length);
        retained->lengths[field] = length;
        retained->text_bytes += length;
        memset(retained->storage.arena + sizeof header + field * sizeof text, 0, sizeof text);
    }
    const uint64_t generation = fresh_generation();
    if (!generation) { retained_destroy(retained); return 0; }
    retained->storage.generation = generation;
    root_holder->retained_bytes += retained->text_bytes;
    root_holder->retained[slot] = retained;
    root_holder->next_free = (slot + 1) % RECORD_LIMIT;
    *out = ores_region_handle(generation, slot + 1);
    return 1;
}

int32_t ores_record_region_retire_flat(int64_t handle, int64_t schema) {
    if (!root_holder || !root_holder->scratch.active || !root_holder->scratch.exclusive) return 0;
    RetainedRecord* retained = retained_lookup(handle);
    if (!retained) {
        /* Startup data in the persistent root still has root lifetime. A
         * scratch-local record must never enter a persistent owner slot. */
        Region* owner;
        RecordHeader header;
        size_t at;
        return lookup(handle, schema, &header, &at, &owner) && owner == &root_holder->root && !header.writable_fields;
    }
    RecordHeader header;
    memcpy(&header, retained->storage.arena, sizeof header);
    if (header.schema != schema) return 0;
    const uint32_t slot = ores_region_handle_slot(handle) - 1;
    root_holder->retained[slot] = NULL;
    root_holder->next_free = slot;
    root_holder->retained_bytes -= retained->text_bytes;
    retained_destroy(retained);
    return 1;
}

int32_t ores_record_region_retained_text(int64_t handle, int64_t schema,
    int64_t field, const char** bytes, size_t* length) {
    Region* owner;
    RecordHeader header;
    size_t at;
    if (!bytes || !length || !lookup(handle, schema, &header, &at, &owner) || field < 0 ||
            (uint64_t)field >= header.count) return 0;
    RetainedRecord* retained = retained_lookup(handle);
    if (!retained) return 2;
    if (!(retained->text_mask & (UINT64_C(1) << (unsigned)field))) return 0;
    *bytes = retained->text[field];
    *length = retained->lengths[field];
    return 1;
}

static RecordResource* find_resource(Region* owner, uint32_t slot) {
    for (RecordResource* attached = owner->resources; attached; attached = attached->next)
        if (attached->slot == slot) return attached;
    return NULL;
}

int32_t ores_record_resource_attach(int64_t handle, int64_t schema,
        void* context, OresRecordResourceDrop drop) {
    RecordHeader header;
    size_t at;
    Region* owner;
    Region* current = current_region();
    const uint32_t slot = ores_region_handle_slot(handle);
    if (!context || !drop || !lookup(handle, schema, &header, &at, &owner) ||
            current != owner || find_resource(owner, slot)) {
        current->failed = 1;
        return 0;
    }
    RecordResource* attachment = allocation_allowed() ? malloc(sizeof *attachment) : NULL;
    if (!attachment) { current->failed = 1; return 0; }
    *attachment = (RecordResource){ owner->resources, slot, context, drop };
    owner->resources = attachment;
    return 1;
}

static RecordResource* require_resource(int64_t handle, int64_t schema,
        OresRecordResourceDrop drop) {
    RecordHeader header;
    size_t at;
    Region* owner;
    Region* current = current_region();
    if (drop && lookup(handle, schema, &header, &at, &owner) && owner == current) {
        RecordResource* resource = find_resource(owner, ores_region_handle_slot(handle));
        if (resource && resource->context && resource->drop == drop) return resource;
    }
    current->failed = 1;
    return NULL;
}

void* ores_record_resource_borrow(int64_t handle, int64_t schema, OresRecordResourceDrop drop) {
    RecordResource* attachment = require_resource(handle, schema, drop);
    return attachment ? attachment->context : NULL;
}

int32_t ores_record_resource_drop(int64_t handle, int64_t schema, OresRecordResourceDrop drop) {
    RecordResource* attachment = require_resource(handle, schema, drop);
    if (!attachment) return 0;
    void* context = attachment->context;
    attachment->context = NULL;
    // Retire before calling the native destructor. Even a callback failure
    // cannot leave a second destruction authority behind.
    attachment->drop(context);
    return 1;
}

int64_t ores_record_round_begin(void) {
    const Region* r = current_region();
    return r->active ? ores_region_handle(r->generation, r->count) : 0;
}

int32_t ores_record_round_end(int64_t mark, int64_t* kept, int64_t count) {
    Region* r = current_region();
    const size_t base = ores_region_handle_slot(mark);
    if (mark <= 0 || !r->active || r->failed || count < 0 || (count && !kept) ||
            ores_region_handle_generation(mark) != r->generation || base >= r->count) return 0;
    for (const RecordResource* attached = r->resources; attached; attached = attached->next) {
        if (attached->slot <= base) continue;
        if (attached->context) return 0; /* still owns something */
        for (int64_t i = 0; i < count; ++i)
            if (kept[i] == ores_region_handle(r->generation, attached->slot)) return 0;
    }
    for (RecordResource** link = &r->resources; *link;) {
        RecordResource* attached = *link;
        if (attached->slot <= base) { link = &attached->next; continue; }
        *link = attached->next;
        free(attached);
    }
    /* Move the kept records down in slot order, which is also arena order. */
    const int64_t end = ores_region_handle(r->generation, r->count);
    size_t top = base, used = r->index[base];
    for (int64_t last = mark;;) {
        int64_t next = 0;
        for (int64_t i = 0; i < count; ++i)
            if (kept[i] > last && kept[i] <= end && (!next || kept[i] < next)) next = kept[i];
        if (!next) break;
        last = next;
        const size_t at = r->index[ores_region_handle_slot(next) - 1];
        RecordHeader header;
        memcpy(&header, r->arena + at, sizeof header);
        const size_t bytes = sizeof header + (size_t)header.count * sizeof(int64_t);
        memmove(r->arena + used, r->arena + at, bytes);
        r->index[top++] = (uint32_t)used;
        used += bytes;
        /* No new handle is above `last`, so none is taken for an old one. */
        const int64_t moved = ores_region_handle(r->generation, top);
        for (int64_t i = 0; i < count; ++i) if (kept[i] == next) kept[i] = moved;
    }
    r->count = top;
    r->used = used;
    return 1;
}

/* One round of a loop: what it makes after the mark goes when it ends. */
int64_t ores_record_region_mark(void) {
    const Region* r = current_region();
    return r->active ? ores_region_handle(r->generation, r->count) : -1;
}
/* The caller proves that no record from after the mark is used again. A mark of
 * another region, or a record with a native resource, frees nothing. */
int32_t ores_record_region_release(int64_t mark) {
    Region* r = current_region();
    const size_t kept = ores_region_handle_slot(mark);
    if (mark < 0 || !r->active || r->failed || kept >= r->count ||
            mark != ores_region_handle(r->generation, kept)) return 0;
    for (const RecordResource* attached = r->resources; attached; attached = attached->next)
        if (attached->slot > kept) return 0;
    r->used = r->index[kept];
    r->count = kept;
    return 1;
}

static int64_t end_region(Region* r) {
    if (!r->active) return 1;
    const int64_t result = r->failed ? 1 : 0;
    while (r->resources) {
        RecordResource* attachment = r->resources;
        r->resources = attachment->next;
        void* context = attachment->context;
        attachment->context = NULL;
        if (context) attachment->drop(context);
        memset(attachment, 0, sizeof *attachment);
        free(attachment);
    }
    if (!r->memory) { /* otherwise giving it back clears it */
        erase_bytes(r->arena, r->arena_capacity);
        erase_bytes(r->index, r->capacity * sizeof(uint32_t));
    }
    atto_region_give(r->memory, r->arena);
    atto_region_give(r->memory, r->index);
    memset(r, 0, sizeof *r);
    return result;
}

int64_t ores_record_region_end(void) {
    if (root_holder) { current_region()->failed = 1; return 1; }
    return end_region(&region);
}

int32_t ores_record_region_root_create_in(OresRecordRegionRootHolder** out, const AttoRegionMemoryV1* memory) {
    if (!out || *out) return 0;
    OresRecordRegionRootHolder* holder = calloc(1, sizeof *holder);
    if (!holder) return 0;
    atomic_init(&holder->attached, 0);
    if (begin_region(&holder->root, memory)) { free(holder); return 0; }
    *out = holder;
    return 1;
}
int32_t ores_record_region_root_create(OresRecordRegionRootHolder** out) {
    return ores_record_region_root_create_in(out, NULL);
}

int32_t ores_record_region_root_attach(OresRecordRegionRootHolder* holder) {
    if (!holder || root_holder || region.active) return 0;
    int detached = 0;
    if (!atomic_compare_exchange_strong_explicit(&holder->attached, &detached, 1,
            memory_order_acquire, memory_order_relaxed)) return 0;
    root_holder = holder;
    return 1;
}

int32_t ores_record_region_root_detach(OresRecordRegionRootHolder* holder) {
    if (!holder || root_holder != holder) return 0;
    root_holder = NULL;
    atomic_store_explicit(&holder->attached, 0, memory_order_release);
    return 1;
}

int32_t ores_record_region_root_drop(OresRecordRegionRootHolder* holder) {
    if (!holder) return 0;
    int detached = 0;
    if (!atomic_compare_exchange_strong_explicit(&holder->attached, &detached, 2,
            memory_order_acquire, memory_order_relaxed)) return 0;
    /* An authenticated root cancellation may retire a parked scratch turn.
     * Both regions are scrubbed even if either became poisoned. */
    if (holder->scratch.active) (void)end_region(&holder->scratch);
    (void)end_region(&holder->root);
    if (holder->retained) {
        for (size_t i = 0; i < RECORD_LIMIT; ++i) retained_destroy(holder->retained[i]);
        free(holder->retained);
    }
    free(holder);
    return 1;
}

int32_t ores_record_region_scratch_begin(void) {
    if (!root_holder || root_holder->root.failed || root_holder->scratch.active) return 0;
    return begin_region(&root_holder->scratch, root_holder->root.memory) == 0;
}

int32_t ores_record_region_scratch_begin_exclusive(void) {
    if (!ores_record_region_scratch_begin()) return 0;
    root_holder->scratch.exclusive = 1;
    return 1;
}

int32_t ores_record_region_scratch_end(void) {
    if (!root_holder || !root_holder->scratch.active) return 0;
    return end_region(&root_holder->scratch) == 0;
}

struct OresDetachedRecordScratch { Region region; uint64_t root_generation; };
int32_t ores_record_region_scratch_detach(OresDetachedRecordScratch** out) {
    if (!root_holder || !root_holder->scratch.active || root_holder->scratch.failed || !out || *out) return 0;
    OresDetachedRecordScratch* scratch = malloc(sizeof *scratch);
    if (!scratch) return 0;
    scratch->region = root_holder->scratch;
    scratch->root_generation = root_holder->root.generation;
    memset(&root_holder->scratch, 0, sizeof root_holder->scratch);
    *out = scratch;
    return 1;
}
int32_t ores_record_region_scratch_attach(OresDetachedRecordScratch** in) {
    if (!root_holder || root_holder->scratch.active || !in || !*in || root_holder->root.failed
            || (*in)->root_generation != root_holder->root.generation) return 0;
    OresDetachedRecordScratch* scratch = *in;
    root_holder->scratch = scratch->region;
    free(scratch);
    *in = NULL;
    return 1;
}
void ores_record_region_scratch_drop(OresDetachedRecordScratch* scratch) {
    if (!scratch) return;
    (void)end_region(&scratch->region);
    free(scratch);
}
