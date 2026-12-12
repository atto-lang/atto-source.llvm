#include "oreslang/runtime/SourceActorStringIngress.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include <string.h>

int ores_source_actor_string_valid_utf8(const char* bytes, size_t size) {
    if (size && !bytes) return 0;
    const unsigned char* data = (const unsigned char*)bytes;
    size_t at = 0;
    while (at < size) {
        const unsigned lead = data[at++];
        if (lead < 0x80) continue;
        unsigned suffix, codepoint, minimum;
        if (lead >= 0xc2 && lead <= 0xdf) {
            suffix = 1; codepoint = lead & 0x1fu; minimum = 0x80;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            suffix = 2; codepoint = lead & 0x0fu; minimum = 0x800;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            suffix = 3; codepoint = lead & 0x07u; minimum = 0x10000;
        } else {
            return 0;
        }
        if (size - at < suffix) return 0;
        for (unsigned i = 0; i < suffix; ++i) {
            const unsigned next = data[at++];
            if ((next & 0xc0u) != 0x80u) return 0;
            codepoint = (codepoint << 6) | (next & 0x3fu);
        }
        if (codepoint < minimum || codepoint > 0x10ffff ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff)) return 0;
    }
    return 1;
}

int oreslang_source_actor_frame_invoke_string(
        OresNativeActorScheduler* scheduler, OresNativeActorRef actor,
        OresNativeActorLogicalFramesV1* frames, OresActorI64Heap* heap,
        OresActorTurn turn, OresSourceActorMessage receive,
        const char* bytes, size_t size, int64_t* out) {
    if (!out || !receive || size > ORES_SOURCE_ACTOR_STRING_MAX_BYTES || (size && !bytes)) return 0;
    char owned[ORES_SOURCE_ACTOR_STRING_MAX_BYTES];
    if (size) memcpy(owned, bytes, size);
    if (!ores_source_actor_string_valid_utf8(owned, size) || ores_string_region_begin(0)) return 0;
    const int64_t handle = ores_string_literal(owned, (int64_t)size);
    int64_t result = 0;
    const int invoked = handle && oreslang_source_actor_frame_invoke_string_handle(
        scheduler, actor, frames, heap, turn, receive, handle, &result);
    const int64_t status = ores_string_region_end();
    if (!invoked || status) return 0;
    *out = result;
    return 1;
}
