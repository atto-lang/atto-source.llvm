#ifndef ORES_NATIVE_SOURCE_MAIL_ACTORS_V1_H
#define ORES_NATIVE_SOURCE_MAIL_ACTORS_V1_H
#include "NativeSourceRecursiveTransferV2.h"
#ifdef __cplusplus
extern "C" {
#endif
/* General actors: receive(ActorMail<T>). Each live receive, start hook and
 * tear_down hook is one compiled stackless state machine whose saved frame
 * lives in the owning actor's private heap and only runs on that actor's
 * scheduler lane.
 * Captures: a receive gets payload, sequence, message ordinal; a start hook
 * gets its init arguments; tear_down gets none. */
enum { ORES_SOURCE_MAIL_ACTOR_ABI_V1 = 1 };
enum { ORES_SOURCE_MAIL_STATE_INT = 1, ORES_SOURCE_MAIL_STATE_BOOL = 2, ORES_SOURCE_MAIL_STATE_TEXT = 3,
       ORES_SOURCE_MAIL_STATE_ARRAY = 4, ORES_SOURCE_MAIL_STATE_TEXT_ARRAY = 5 };
enum { ORES_SOURCE_SEND_FULL = 1, ORES_SOURCE_SEND_CLOSED = 2, ORES_SOURCE_SEND_TERMINATED = 3, ORES_SOURCE_SEND_QUOTA = 4 };
typedef struct {
    OresSourceTaskPrepareV2 prepare;
    OresSourceTaskInitV1 init;
    OresSourceTaskResumeV1 resume;
    OresSourceTaskRetireV1 retire;
} OresSourceMailCallbacksV1;
/* How an actor takes its turns: the `serial` word of its descriptor. A runtime
 * that does not know a bit refuses the program. */
/* HOSTED: the actor is durable or calls `self.send`, so only a host may start it,
 * as a saved actor. */
/* CONVERSES: the actor implements a protocol. Only whoever started it talks to
 * it, so it stops when that task or turn fails. */
enum {
    ORES_SOURCE_MAIL_ACTOR_SERIAL = 1,
    ORES_SOURCE_MAIL_ACTOR_ISOLATED = 2,
    ATTO_SOURCE_MAIL_ACTOR_HOSTED = 4,
    ATTO_SOURCE_MAIL_ACTOR_CONVERSES = 8
};
typedef struct {
    uint32_t abi_version, struct_size;
    const char *name_utf8;
    uint64_t name_bytes;
    const OresSourceValueLayoutV2 *messages;
    uint64_t message_count;
    const OresSourceValueLayoutV2 *init_shapes;
    uint64_t init_count;
    const uint64_t *state_kinds;
    uint64_t state_count, serial;
    OresSourceMailCallbacksV1 start, receive, tear_down;
} OresSourceMailActorDescriptorV1;
/* The compiled guest defines both symbols, or neither. */
extern const uint64_t oreslang_source_mail_actor_count_v1;
extern const OresSourceMailActorDescriptorV1 oreslang_source_mail_actor_table_v1[];

int32_t ores_source_mail_spawn_bounded(uint64_t descriptor, const int64_t *args, uint64_t count,
                                       const OresSourceValueAccessV2 *access, uint64_t workers, uint64_t capacity, int64_t *out);
int32_t ores_source_mail_spawn(uint64_t descriptor, const int64_t *args, uint64_t count,
                               const OresSourceValueAccessV2 *access, uint64_t under_workers, int64_t *out_actor);
/* OK writes the accepted sequence. ERROR reports FULL, CLOSED or TERMINATED;
 * nothing was admitted. */
/* A message that waits for its answer. OK writes a future for
 * ores_source_cli_actor_await_request and ores_source_cli_actor_request_result_v2,
 * also when the actor refuses the message. `reply` describes the answer. With
 * `limited` the caller waits at most `timeout_ms`. */
int32_t atto_source_mail_request_v1(int64_t actor, uint64_t message, int64_t payload, const OresSourceValueAccessV2 *access,
                                    const OresSourceValueLayoutV2 *reply, uint64_t limited, int64_t timeout_ms, int64_t *out_future);
/* The answer of the running receive. Its caller gets it when the receive ends
 * without a failure. ERROR when it has one already. */
int32_t atto_source_mail_reply_v1(int64_t value, const OresSourceValueLayoutV2 *layout, const OresSourceValueAccessV2 *access,
                                  OresSourceErrorV1 *error);
int32_t ores_source_mail_send(int64_t actor, uint64_t message, int64_t payload, const OresSourceValueAccessV2 *access,
                              int64_t *out_sequence, OresSourceErrorV1 *error);
/* 1 while a start hook runs for an incarnation after the first, which sees
 * the stored state. The hook then writes no field its first value. */
int32_t ores_source_mail_restarted(int64_t *out);
/* Ends the running receive's step at an await that did not park, and returns
 * the await status it was given. Outside a general actor it does nothing. */
int32_t ores_source_mail_commit(int64_t status);
/* Only in a runtime that records actor events, and only called by a guest that
 * was compiled for debugging: the next spawn, start, send or broadcast of this
 * thread comes from statement `row` of the list that the 32 bytes at `sites`
 * name. It changes nothing that the guest can observe. */
void atto_source_mail_site_v1(const uint8_t *sites, uint64_t row);
/* As above, right before the running code fails in statement `row`, or passes
 * on the failure of a callee. The first call of a turn or hook counts. Reasons:
 * 1 throw, 2 raise, 3 panic, 4 overflow, 5 division by zero, 6 shift count,
 * 7 out of bounds, 8 anything else. */
void atto_source_mail_fault_v1(const uint8_t *sites, uint64_t row, uint64_t reason);
/* As above, where the running code goes on from a failure: first thing in the
 * `catch` that statement `row` has, or after its `trap!`. The turn forgets the
 * failure. Code that fails on, such as a `catch` of another type, must not call it. */
void atto_source_mail_caught_v1(const uint8_t *sites, uint64_t row);
/* As above, right before the running code returns to the runtime to wait in
 * statement `row`. */
void atto_source_mail_wait_v1(const uint8_t *sites, uint64_t row);
/* ActorSlot: reserve opens the mailbox, start runs the actor once, and drop
 * ends a slot that was never started. */
int32_t ores_source_mail_reserve(uint64_t descriptor, int64_t *out_actor);
int32_t ores_source_mail_start(int64_t actor, const int64_t *args, uint64_t count, const OresSourceValueAccessV2 *access);
int32_t ores_source_mail_slot_drop(int64_t actor);
/* A target list is the text "actor:message,actor:message,". targets writes 0
 * for a valid list, else 1 duplicate, 2 invalid or 3 over the limit.
 * broadcast sends one payload to every target in order and writes a text of
 * one digit each: 0 admitted, 1 full, 2 closed, 3 terminated. report reads
 * it: 0 the status at index, 1 the count, 2 the admitted count. */
int32_t ores_source_mail_targets(int64_t entries, int64_t limit, int64_t *out);
int32_t ores_source_mail_broadcast(int64_t entries, int64_t payload, const OresSourceValueAccessV2 *access, int64_t *out);
int32_t ores_source_mail_report(int64_t report, uint64_t what, int64_t index, int64_t *out);
int32_t ores_source_mail_state_get(uint64_t field, int64_t *out);
int32_t ores_source_mail_state_set(uint64_t field, int64_t value);
/* self.send: an output of the message that a saved actor handles. kind is 1 int,
 * 2 bool, 3 String. The host saves it together with the state, then delivers it. */
int32_t atto_source_mail_output_v1(uint64_t kind, int64_t value);
/* Arrays in state, counted in state_kinds order. An actor owns one region with
 * one array for each. Their tokens last as long as the incarnation, so every
 * hook works on them in place.
 * state_arrays names the region and its tokens for a new hook. state_touch
 * announces writes: the first in a turn keeps the committed elements for a
 * rollback. state_assign takes the elements of an array of the hook. */
int32_t ores_source_mail_state_arrays(uint64_t count, int64_t *out_region, int64_t *out_tokens);
int32_t ores_source_mail_state_touch(uint64_t first, uint64_t count);
int32_t ores_source_mail_state_assign(uint64_t array, int64_t region, int64_t token);
/* actor_await_spawn_v2, actor_spawn_result_v2, actor_stop, actor_await_done
 * and actor_done_result also accept a general actor. */
#ifdef __cplusplus
}
static_assert(sizeof(OresSourceMailCallbacksV1) == 32 && sizeof(OresSourceMailActorDescriptorV1) == 176, "mail actor descriptor ABI");
#else
_Static_assert(sizeof(OresSourceMailCallbacksV1) == 32 && sizeof(OresSourceMailActorDescriptorV1) == 176, "mail actor descriptor ABI");
#endif
#endif
