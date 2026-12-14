#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int64_t (*OresSourceTaskI64Producer)(void);

typedef enum {
    ORES_SOURCE_TASK_OK = 0,
    ORES_SOURCE_TASK_INVALID = 1,
    ORES_SOURCE_TASK_WOULD_DEADLOCK = 2,
    ORES_SOURCE_TASK_ALREADY_CONSUMED = 3,
    ORES_SOURCE_TASK_RESOURCE_EXHAUSTED = 4,
    /* This narrow scalar Task ABI has no actor-incarnation routing.
     * An actor task must NEVER silently use its synthetic native pool. */
    ORES_SOURCE_TASK_ACTOR_POOL_UNSUPPORTED = 5,
    /* A different carrier would need a resumable await path. */
    ORES_SOURCE_TASK_CARRIER_WAIT_UNSUPPORTED = 6
} OresSourceTaskStatus;

/*
 * First source Task<int> runtime slice.
 *
 * A producer is submitted to one shared native scheduler pool. start() never
 * runs guest producer code inline. await() is external-host glue only and
 * rejects every scheduler carrier; no guest carrier may park on a Task.
 *
 * V1 deliberately permits one live capture-free Task per source process.
 * This is a narrow compiler/runtime bridge, not the final generic Task ABI.
 */
int oreslang_source_task_start_i64_checked(
    OresSourceTaskI64Producer producer, void** out_task);
void* oreslang_source_task_start_i64(OresSourceTaskI64Producer producer);

int oreslang_source_task_await_i64_checked(void* task, int64_t* out_result);
int64_t oreslang_source_task_await_i64(void* task);

/*
 * First compiler-backed TaskLocal<int> specialization, one inline i64 slot
 * per admitted SourceTaskI64. Checked APIs return zero outside that Task's
 * current authenticated actor-scheduler callback, including on foreign
 * pthreads and after retirement. The compiler uses aborting variants only
 * after verifying the closed-world TaskLocal<int>.set/get source pattern.
 *
 * NOT the full generic TaskLocal<T> ABI: no arbitrary key, propagation,
 * suspend/resume or actor/request-context privilege is provided here.
 */
/*
 * Trusted compiler/runtime-only fixed-key substrate: eight preallocated i64
 * cells per admitted SourceTask, zero dynamic allocations and no read beyond
 * the key bound. Raw numeric slot selection is NEVER exposed to .atto guests:
 * a future compiler must resolve typed static keys to slots under an
 * ownership/type-checked AOT plan before calling this host-only API.
 */
#define ORES_SOURCE_TASK_LOCAL_I64_SLOTS 8u

/*
 * Compiler-generated typed key tag: high byte 0x49 ('I', i64), low 56 bits
 * deterministic hash of the static source key. This is a type/identity
 * integrity check, NOT an unforgeable bearer capability or arbitrary T ABI.
 * The guest compiler supplies slot and tag constants; source cannot choose
 * numeric slots or call these reserved ABI functions.
 */
#define ORES_SOURCE_TASK_LOCAL_I64_TAG_PREFIX UINT64_C(0x4900000000000000)
#define ORES_SOURCE_TASK_LOCAL_I64_TAG_MASK UINT64_C(0xff00000000000000)
int oreslang_source_task_local_i64_set_keyed_checked(
    uint32_t slot, uint64_t tag, int64_t value);
int oreslang_source_task_local_i64_get_keyed_checked(
    uint32_t slot, uint64_t tag, int64_t* out_value);
int oreslang_source_task_local_i64_clear_keyed_checked(
    uint32_t slot, uint64_t tag);
void oreslang_source_task_local_i64_set_keyed(
    uint32_t slot, uint64_t tag, int64_t value);
int64_t oreslang_source_task_local_i64_get_keyed(
    uint32_t slot, uint64_t tag);
int oreslang_source_task_local_i64_set_slot_checked(
    uint32_t slot, int64_t value);
int oreslang_source_task_local_i64_get_slot_checked(
    uint32_t slot, int64_t* out_value);
int oreslang_source_task_local_i64_clear_slot_checked(uint32_t slot);

int oreslang_source_task_local_i64_set_checked(int64_t value);
int oreslang_source_task_local_i64_get_checked(int64_t* out_value);
void oreslang_source_task_local_i64_set(int64_t value);
int64_t oreslang_source_task_local_i64_get(void);

/*
 * Called by the compiler-owned native main wrapper after the guest main has
 * consumed its Task. Physically drains/stops the scheduler before releasing
 * the Task object. Returns 1 on clean retirement, 0 on contract violation.
 * Every native scheduler carrier is rejected before teardown or waiting.
 */
int oreslang_source_task_runtime_shutdown(void);

#ifdef __cplusplus
}
#endif
