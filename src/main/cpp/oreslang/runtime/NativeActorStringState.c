#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/SourceActorStringIngress.h"
#include "oreslang/runtime/NativeProcessValues.h"

int ores_actor_i64_heap_string_field_try_init(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t handle, int writable) {
    const char* bytes = NULL;
    size_t size = 0;
    return ores_string_region_view(handle, &bytes, &size)
        && ores_source_actor_string_valid_utf8(bytes, size)
        && ores_actor_heap_bytes_field_try_init(heap, domain, epoch, index, bytes, size, writable);
}

int ores_actor_i64_heap_string_field_try_write(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t handle) {
    const char* bytes = NULL;
    size_t size = 0;
    return ores_string_region_view(handle, &bytes, &size)
        && ores_source_actor_string_valid_utf8(bytes, size)
        && ores_actor_heap_bytes_field_try_write(heap, domain, epoch, index, bytes, size);
}

int ores_actor_i64_heap_string_field_try_read(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, uint64_t index, int64_t* out) {
    const char* bytes = NULL;
    size_t size = 0;
    if (!out || !ores_actor_heap_bytes_field_try_view(heap, domain, epoch, index, &bytes, &size)) return 0;
    const int64_t copy = ores_string_region_owned_copy(bytes, size);
    if (!copy) return 0;
    *out = copy;
    return 1;
}

int ores_actor_i64_heap_unique_id(OresActorI64Heap* heap, uint64_t domain,
        uint64_t epoch, int64_t* out) {
    const OresActorTurn turn = {domain, epoch};
    if (!out || !ores_actor_i64_heap_is_current(heap, turn)) return 0;
    return ores_source_process_unique_id(out);
}
