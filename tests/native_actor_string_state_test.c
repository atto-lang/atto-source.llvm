#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeProcessValues.h"
#include <assert.h>
#include <pthread.h>

typedef struct {
    OresActorI64Heap* heap;
    OresActorTurn old_turn;
} Fixture;

static void* next_turn(void* raw) {
    Fixture* f = raw;
    OresActorTurn turn = ores_actor_i64_heap_enter(f->heap, 1, 1);
    assert(!ores_string_region_begin(0));
    int64_t value = -1;
    assert(!ores_actor_i64_heap_string_field_try_read(f->heap, f->old_turn.domain,
        f->old_turn.epoch, 0, &value) && value == -1);
    assert(ores_actor_i64_heap_string_field_try_read(f->heap, turn.domain, turn.epoch, 0, &value));
    assert(ores_string_equal(value, ores_string_literal("é", 2)));
    const int64_t replacement = ores_string_literal("new", 3);
    assert(ores_actor_i64_heap_string_field_try_write(f->heap, turn.domain, turn.epoch, 0, replacement));
    // Returned String is owned by the current invocation even when the actor
    // replaces its state allocation before the invocation retires.
    assert(ores_string_equal(value, ores_string_literal("é", 2)));
    assert(!ores_actor_i64_heap_field_try_read(f->heap, turn.domain, turn.epoch, 0, &value));
    assert(!ores_actor_i64_heap_field_try_write(f->heap, turn.domain, turn.epoch, 0, 42));
    assert(!ores_actor_i64_heap_string_field_try_write(f->heap, turn.domain, turn.epoch, 1, replacement));
    assert(ores_actor_i64_heap_string_field_try_read(f->heap, turn.domain, turn.epoch, 0, &value));
    assert(ores_string_equal(value, replacement));
    int64_t first = 0, second = 0;
    assert(ores_actor_i64_heap_unique_id(f->heap, turn.domain, turn.epoch, &first));
    assert(ores_actor_i64_heap_unique_id(f->heap, turn.domain, turn.epoch, &second));
    assert(!ores_string_equal(first, second));
    int64_t process_id = 0, a = 0, b = 0, realtime = 0;
    assert(ores_source_process_unique_id(&process_id));
    assert(!ores_string_equal(process_id, first) && !ores_string_equal(process_id, second));
    assert(ores_source_process_monotonic_ns(&a));
    assert(ores_source_process_monotonic_ns(&b) && b >= a);
    assert(ores_source_process_unix_ms(&realtime) && realtime > 0);
    assert(!ores_string_region_end());
    ores_actor_i64_heap_leave(f->heap, turn);
    return NULL;
}

int main(void) {
    Fixture f = {ores_actor_i64_heap_open(1, 1, 2), {0, 0}};
    assert(f.heap);
    f.old_turn = ores_actor_i64_heap_enter(f.heap, 1, 1);
    assert(!ores_string_region_begin(0));
    char input[] = "é";
    int64_t handle = ores_string_literal(input, 2);
    assert(ores_actor_i64_heap_string_field_try_init(f.heap, f.old_turn.domain, f.old_turn.epoch, 0, handle, 1));
    assert(!ores_actor_i64_heap_string_field_try_init(f.heap, f.old_turn.domain, f.old_turn.epoch, 0, handle, 1));
    assert(ores_actor_i64_heap_field_try_init(f.heap, f.old_turn.domain, f.old_turn.epoch, 1, 42, 1));
    input[0] = '!'; input[1] = '!';
    assert(!ores_string_region_end());
    ores_actor_i64_heap_leave(f.heap, f.old_turn);
    pthread_t carrier;
    assert(!pthread_create(&carrier, NULL, next_turn, &f));
    assert(!pthread_join(carrier, NULL));
    assert(atto_actor_heap_adopt_v1(f.heap, 1, 1, 2) == ATTO_ACTOR_HEAP_UPGRADE_SHAPE);
    ores_actor_i64_heap_retire(f.heap);
    assert(ores_actor_i64_heap_try_destroy(f.heap));
}
