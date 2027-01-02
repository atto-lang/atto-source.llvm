#include "oreslang/runtime/FreestandingSourceActor.h"

/* Host-independent implementation of the compiler's existing actor-field ABI.
 * This single-core prototype is trusted-main-only: raw C pointers are not
 * guest capabilities. It has no heap, libc, POSIX, atomics or thread usage. */
struct OresActorI64Heap {
    uint64_t domain;
    uint64_t epoch;
    uint64_t *cells;
    uint32_t field_count;
    uint32_t init_mask;
    uint32_t mutable_mask;
    uint32_t in_turn;
    uint32_t initializing;
};
typedef struct {
    OresKernelRef ref;
    OresSourceActorMessage handler;
    struct OresActorI64Heap heap;
    uint32_t issued;
    uint32_t stopped;
} SourceSlot;
static OresKernel scheduler;
static SourceSlot slots[ORES_KERNEL_ACTORS];
static OresFreestandingActorStats summary;
static SourceSlot *current;
static uint32_t ready;
static uint32_t issued;
/* One checked int parameter frame per synchronous handler turn. */
static uint32_t frame_active;
static uint32_t frame_stored;
static int64_t frame_value;

static void reject(void) {
    /* A violated compiler/CONTROL contract cannot become a silent success. */
    __builtin_trap();
    for (;;) {}
}
static void ensure_ready(void) {
    if (!ready) {
        if (ores_kernel_init(&scheduler) != ORES_KERNEL_OK) reject();
        ready = 1;
    }
}
static SourceSlot *get_actor(void *p) {
    for (uint32_t i = 0; i < issued; ++i) {
        if (p != (void *)&slots[i]) continue;
        SourceSlot *s = &slots[i];
        if (!s->issued || s->stopped || s->ref.owner != &scheduler ||
            s->ref.slot >= ORES_KERNEL_ACTORS) reject();
        OresKernelActor *k = &scheduler.actors[s->ref.slot];
        if (!k->active || k->generation != s->ref.generation) reject();
        return s;
    }
    reject();
    return 0;
}
static void begin(SourceSlot *s, uint32_t initializing) {
    if (current || s->heap.in_turn || s->heap.epoch == UINT64_MAX) reject();
    current = s;
    s->heap.in_turn = 1;
    s->heap.initializing = initializing;
    s->heap.epoch++;
}
static void finish(SourceSlot *s) {
    if (current != s || !s->heap.in_turn || frame_active) reject();
    s->heap.in_turn = 0;
    s->heap.initializing = 0;
    current = 0;
}
static int deliver(uint64_t fields[ORES_KERNEL_FIELDS], int64_t payload,
                   int64_t *result) {
    for (uint32_t i = 0; i < issued; ++i) {
        SourceSlot *s = &slots[i];
        if (!s->issued || s->stopped || s->heap.cells != fields) continue;
        if (!s->handler || s->ref.owner != &scheduler ||
            scheduler.actors[s->ref.slot].generation != s->ref.generation)
            reject();
        begin(s, 0);
        *result = s->handler((OresActorI64Heap *)&s->heap,
                             s->heap.domain, s->heap.epoch, payload);
        finish(s);
        if (summary.delivered != UINT64_MAX) summary.delivered++;
        summary.last_result[s->ref.slot] = *result;
        return 1;
    }
    reject();
    return 0;
}
void *oreslang_source_actor_spawn(OresSourceActorInit init,
                                  OresSourceActorMessage handler,
                                  uint64_t fields) {
    ensure_ready();
    if (!init || !handler || fields > ORES_KERNEL_FIELDS ||
        issued >= ORES_KERNEL_ACTORS || scheduler.executing || current)
        reject();
    SourceSlot *s = &slots[issued];
    if (ores_kernel_spawn(&scheduler, deliver, &s->ref) != ORES_KERNEL_OK)
        reject();
    s->issued = 1;
    s->stopped = 0;
    s->handler = handler;
    s->heap.domain = ((uint64_t)s->ref.generation << 32) | (s->ref.slot + 1u);
    s->heap.epoch = 0;
    s->heap.cells = scheduler.actors[s->ref.slot].fields;
    s->heap.field_count = (uint32_t)fields;
    s->heap.init_mask = 0;
    s->heap.mutable_mask = 0;
    s->heap.in_turn = 0;
    issued++;
    begin(s, 1);
    init((OresActorI64Heap *)&s->heap, s->heap.domain, s->heap.epoch);
    finish(s);
    if (s->heap.init_mask != ((UINT32_C(1) << (uint32_t)fields) - 1u)) reject();
    summary.spawned++;
    return s;
}
void oreslang_source_actor_send(void *ref, int64_t payload) {
    if (current || scheduler.executing) reject();
    SourceSlot *s = get_actor(ref);
    if (ores_kernel_send(&scheduler, s->ref, payload) != ORES_KERNEL_OK)
        reject();
}
void oreslang_source_actor_stop(void *ref) {
    if (current || scheduler.executing) reject();
    SourceSlot *s = get_actor(ref);
    if (ores_kernel_stop(&scheduler, s->ref) != ORES_KERNEL_OK) reject();
    uint32_t left = ORES_KERNEL_ACTORS * (ORES_KERNEL_MAILBOX + 1u) + 1u;
    while (scheduler.actors[s->ref.slot].active &&
           scheduler.actors[s->ref.slot].generation == s->ref.generation) {
        if (!left--) reject();
        OresKernelTick t = ores_kernel_tick(&scheduler);
        if (t != ORES_KERNEL_DELIVERED && t != ORES_KERNEL_RETIRED) reject();
    }
    s->stopped = 1;
    s->heap.cells = 0;
    s->heap.domain = 0;
    s->heap.epoch = 0;
    s->heap.field_count = 0;
    s->heap.init_mask = 0;
    s->heap.mutable_mask = 0;
    s->heap.in_turn = 0;
    s->heap.initializing = 0;
    s->handler = 0;
    if (summary.retired != UINT32_MAX) summary.retired++;
}
static int heap_live(const OresActorI64Heap *heap, uint64_t domain,
                     uint64_t epoch, uint64_t index) {
    if (!current || heap != &current->heap) return 0;
    const struct OresActorI64Heap *h = &current->heap;
    return current->issued && !current->stopped && h->in_turn && h->cells &&
        h->domain == domain && h->epoch == epoch && index < h->field_count &&
        current->ref.owner == &scheduler &&
        scheduler.actors[current->ref.slot].active &&
        scheduler.actors[current->ref.slot].generation == current->ref.generation;
}
/* A denied access changes nothing and returns zero; compiled guest code then
 * calls oreslang_source_actor_panic. */
int ores_actor_i64_heap_field_try_init(OresActorI64Heap *heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t initial, int writable) {
    if (!heap_live(heap, domain, epoch, index) || (writable != 0 && writable != 1))
        return 0;
    const uint32_t bit = UINT32_C(1) << (uint32_t)index;
    if (!heap->initializing || (heap->init_mask & bit)) return 0;
    heap->cells[index] = (uint64_t)initial;
    heap->init_mask |= bit;
    if (writable) heap->mutable_mask |= bit;
    return 1;
}
int ores_actor_i64_heap_field_try_read(OresActorI64Heap *heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t *out) {
    if (!out || !heap_live(heap, domain, epoch, index) ||
        !(heap->init_mask & (UINT32_C(1) << (uint32_t)index))) return 0;
    *out = (int64_t)heap->cells[index];
    return 1;
}
int ores_actor_i64_heap_field_try_write(OresActorI64Heap *heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t value) {
    if (!heap_live(heap, domain, epoch, index) || heap->initializing) return 0;
    const uint32_t bit = UINT32_C(1) << (uint32_t)index;
    if (!(heap->init_mask & bit) || !(heap->mutable_mask & bit)) return 0;
    heap->cells[index] = (uint64_t)value;
    return 1;
}
/* Strict forms used by trusted C callers: a denied access stops the machine. */
void ores_actor_i64_heap_field_init(OresActorI64Heap *heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t initial) {
    if (!ores_actor_i64_heap_field_try_init(heap, domain, epoch, index, initial, 0)) reject();
}
void ores_actor_i64_heap_field_init_mutable(OresActorI64Heap *heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t initial) {
    if (!ores_actor_i64_heap_field_try_init(heap, domain, epoch, index, initial, 1)) reject();
}
int64_t ores_actor_i64_heap_field_read(OresActorI64Heap *heap, uint64_t domain,
        uint64_t epoch, uint64_t index) {
    int64_t value = 0;
    if (!ores_actor_i64_heap_field_try_read(heap, domain, epoch, index, &value)) reject();
    return value;
}
void ores_actor_i64_heap_field_write(OresActorI64Heap *heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t value) {
    if (!ores_actor_i64_heap_field_try_write(heap, domain, epoch, index, value)) reject();
}

/* Checked actor IDs. Slots are never reissued, so an ID names one actor. */
static SourceSlot *actor_by_id(OresSourceActorId id) {
    const uint64_t index = id & UINT32_MAX;
    if (index == 0 || index > issued) reject();
    SourceSlot *s = get_actor(&slots[index - 1u]);
    if (s->heap.domain != id) reject();
    return s;
}
OresSourceActorId oreslang_source_actor_spawn_id(OresSourceActorInit init,
        OresSourceActorMessage handler, uint64_t fields) {
    return ((SourceSlot *)oreslang_source_actor_spawn(init, handler, fields))->heap.domain;
}
void oreslang_source_actor_send_id(OresSourceActorId actor, int64_t payload) {
    oreslang_source_actor_send(actor_by_id(actor), payload);
}
void oreslang_source_actor_stop_id(OresSourceActorId actor) {
    oreslang_source_actor_stop(actor_by_id(actor));
}

int oreslang_source_actor_frame_push(void) {
    if (!current || current->heap.initializing || frame_active) reject();
    frame_active = 1;
    frame_stored = 0;
    return 1;
}
int oreslang_source_actor_frame_store_i64(int64_t value) {
    if (!frame_active || frame_stored) reject();
    frame_value = value;
    frame_stored = 1;
    return 1;
}
int oreslang_source_actor_frame_load_i64(int64_t *out) {
    if (!frame_active || !frame_stored || !out) reject();
    *out = frame_value;
    return 1;
}
int oreslang_source_actor_frame_pop(void) {
    if (!frame_active) reject();
    frame_active = 0;
    frame_stored = 0;
    frame_value = 0;
    return 1;
}
/* There is no supervisor to restart a failed turn, so a guest failure stops
 * the machine instead of reporting a result. */
void oreslang_source_actor_panic(void) { reject(); }

void ores_freestanding_source_stats(OresFreestandingActorStats *out) {
    if (!out || current || scheduler.executing) reject();
    out->spawned = summary.spawned;
    out->retired = summary.retired;
    out->delivered = summary.delivered;
    for (uint32_t i = 0; i < ORES_KERNEL_ACTORS; ++i)
        out->last_result[i] = summary.last_result[i];
}
