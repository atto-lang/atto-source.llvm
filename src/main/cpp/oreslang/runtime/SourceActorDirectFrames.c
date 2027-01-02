/* Receiver-frame ABI for hosts that call a compiled actor handler directly
 * and own the turn themselves, such as the native HTTP server. Hosts that use
 * the source actor runtime link SourceActorBootstrap.c instead; linking both is
 * a duplicate-symbol error. Each carrier thread holds at most one frame. Any
 * violation aborts, because there is no supervised actor to fail. */
#include <stdint.h>
#include <stdlib.h>

int oreslang_source_actor_frame_push(void);
int oreslang_source_actor_frame_store_i64(int64_t value);
int oreslang_source_actor_frame_load_i64(int64_t* out);
int oreslang_source_actor_frame_pop(void);
void oreslang_source_actor_panic(void);

static _Thread_local int frame_active;
static _Thread_local int frame_stored;
static _Thread_local int64_t frame_value;

int oreslang_source_actor_frame_push(void) {
    if (frame_active) abort();
    frame_active = 1;
    frame_stored = 0;
    return 1;
}
int oreslang_source_actor_frame_store_i64(int64_t value) {
    if (!frame_active) abort();
    frame_value = value;
    frame_stored = 1;
    return 1;
}
int oreslang_source_actor_frame_load_i64(int64_t* out) {
    if (!frame_active || !frame_stored || !out) abort();
    *out = frame_value;
    return 1;
}
int oreslang_source_actor_frame_pop(void) {
    if (!frame_active) abort();
    frame_active = 0;
    frame_stored = 0;
    frame_value = 0;
    return 1;
}
void oreslang_source_actor_panic(void) { abort(); }
