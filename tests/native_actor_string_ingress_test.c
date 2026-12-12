#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/SourceActorStringIngress.h"
#include <assert.h>
#include <stdint.h>

extern int oreslang_source_actor_frame_push(void);
extern int oreslang_source_actor_frame_pop(void);
extern int oreslang_source_actor_frame_store_i64(int64_t);
extern int oreslang_source_actor_frame_store_string(int64_t);
extern int oreslang_source_actor_frame_load_string(int64_t*);

static const char message[] = {'a', '\0', (char)0xf0, (char)0x9f, (char)0x98, (char)0x80};

static int64_t receive_string(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch, int64_t payload) {
    (void)heap; (void)domain; (void)epoch;
    if (!oreslang_source_actor_frame_push() || !oreslang_source_actor_frame_store_string(payload))
        return -1;
    int64_t loaded = 0;
    assert(oreslang_source_actor_frame_load_string(&loaded));
    assert(ores_string_equal(loaded, ores_string_literal(message, sizeof(message))));
    assert(ores_string_starts_with(loaded, ores_string_literal(message, 2)));
    assert(oreslang_source_actor_frame_pop());
    return 42;
}

static int64_t receive_scalar(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch, int64_t payload) {
    (void)heap; (void)domain; (void)epoch;
    assert(oreslang_source_actor_frame_push());
    assert(!oreslang_source_actor_frame_store_i64(payload));
    return 0;
}

typedef struct {
    OresNativeActorScheduler* scheduler;
    OresNativeActorRef actor;
    OresActorI64Heap* heap;
    OresNativeActorLogicalFramesV1* frames;
} Fixture;

static void deliver(void* context, size_t slot, uint64_t unused) {
    (void)unused;
    Fixture* fixture = context;
    OresNativeActorScheduler* scheduler = fixture->scheduler;
    const OresNativeActorRef actor = fixture->actor;
    OresActorI64Heap* heap = fixture->heap;
    OresNativeActorLogicalFramesV1* frames = fixture->frames;
    const OresActorTurn turn = ores_actor_i64_heap_enter(heap, slot + 1, actor.generation);
    int64_t result = -17;
    const OresActorTurn stale = {turn.domain, turn.epoch + 1};
    const char invalid[] = {(char)0xed, (char)0xa0, (char)0x80};
    assert(!oreslang_source_actor_frame_invoke_string(scheduler, actor, frames, heap, stale,
        receive_string, message, sizeof(message), &result));
    assert(!oreslang_source_actor_frame_invoke_string(scheduler, actor, frames, heap, turn,
        receive_string, invalid, sizeof(invalid), &result));
    assert(!oreslang_source_actor_frame_invoke_string(scheduler, actor, frames, heap, turn,
        receive_string, message, ORES_SOURCE_ACTOR_STRING_MAX_BYTES + 1, &result));
    assert(!oreslang_source_actor_frame_invoke_string(scheduler, actor, frames, heap, turn,
        receive_scalar, message, sizeof(message), &result));
    assert(!oreslang_source_actor_frame_invoke_scalar(scheduler, actor, frames, heap, turn,
        receive_string, 1, &result));
    assert(result == -17);
    assert(!ores_string_region_is_healthy());
    assert(oreslang_source_actor_frame_invoke_string(scheduler, actor, frames, heap, turn,
        receive_string, message, sizeof(message), &result));
    assert(result == 42);
    assert(!ores_string_region_is_healthy());
    ores_actor_i64_heap_leave(heap, turn);
}

int main(void) {
    Fixture fixture = {0};
    fixture.scheduler = ores_native_actor_scheduler_open(1, 4, 1, deliver, &fixture);
    assert(fixture.scheduler);
    fixture.actor = ores_native_actor_scheduler_spawn(fixture.scheduler, 0);
    assert(fixture.actor.scheduler_domain != 0);
    fixture.heap = ores_actor_i64_heap_open(1, fixture.actor.generation, 1);
    fixture.frames = ores_logical_frames_v1_open(1, fixture.actor.generation, 1, 16, 64);
    assert(fixture.heap && fixture.frames);
    assert(ores_native_actor_scheduler_try_send(fixture.scheduler, fixture.actor, 0) == ORES_NATIVE_SEND_ACCEPTED);
    assert(ores_native_actor_scheduler_drain(fixture.scheduler));
    assert(ores_native_actor_scheduler_completed(fixture.scheduler) == 1);
    ores_native_actor_scheduler_retire(fixture.scheduler);
    assert(ores_native_actor_scheduler_try_destroy(fixture.scheduler));
    assert(ores_logical_frames_v1_close(fixture.frames));
    ores_actor_i64_heap_retire(fixture.heap);
    assert(ores_actor_i64_heap_try_destroy(fixture.heap));
}
