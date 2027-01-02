/* Exercise real SourceActorBootstrap + NativeOresVM root-supervisor bridge.
 * Synthetic native receiver callbacks use the same statically linked ABI
 * emitted by LLVM. This is not a generated .atto module or guest AOT proof. */
#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/SourceActorBootstrap.h"
#include <stdatomic.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "SOURCE_ACTOR_FAILURE_BRIDGE_FAIL line=%d expr=%s\n", __LINE__, #c); \
    abort(); } } while (0)

extern int oreslang_source_actor_frame_push(void);
extern int oreslang_source_actor_frame_store_i64(int64_t value);
extern int oreslang_source_actor_frame_load_i64(int64_t* out);
extern int oreslang_source_actor_frame_pop(void);

static atomic_int a_first, a_failed, b_finished;

static void initialize(OresActorI64Heap* heap, uint64_t domain, uint64_t epoch) {
    (void)heap; (void)domain; (void)epoch;
}
static int64_t receiver_a(OresActorI64Heap* heap, uint64_t domain,
                          uint64_t epoch, int64_t message) {
    (void)heap; (void)domain; (void)epoch;
    CHECK(oreslang_source_actor_frame_push());
    if (message == 7) {
        /* A second push violates the one-root-frame contract; it must
         * poison only actor A, not return a fake successful zero message. */
        CHECK(!oreslang_source_actor_frame_push());
        atomic_store_explicit(&a_failed, 1, memory_order_release);
        return 0;
    }
    CHECK(message == 9);
    CHECK(oreslang_source_actor_frame_store_i64(message));
    int64_t restored = 0;
    CHECK(oreslang_source_actor_frame_load_i64(&restored));
    CHECK(restored == 9);
    CHECK(oreslang_source_actor_frame_pop());
    atomic_store_explicit(&a_first, 1, memory_order_release);
    return restored;
}
static int64_t receiver_b(OresActorI64Heap* heap, uint64_t domain,
                          uint64_t epoch, int64_t message) {
    (void)heap; (void)domain; (void)epoch;
    CHECK(message == 42);
    CHECK(oreslang_source_actor_frame_push());
    CHECK(oreslang_source_actor_frame_store_i64(message));
    int64_t restored = 0;
    CHECK(oreslang_source_actor_frame_load_i64(&restored));
    CHECK(restored == 42);
    CHECK(oreslang_source_actor_frame_pop());
    atomic_store_explicit(&b_finished, 1, memory_order_release);
    return restored;
}
static void wait_bool(const atomic_int* value) {
    for (int retry = 0; retry < 4000; ++retry) {
        if (atomic_load_explicit(value, memory_order_acquire) != 0) return;
        struct timespec t = {0, 1000000};
        nanosleep(&t, NULL);
    }
    CHECK(0);
}
extern void oreslang_source_actor_panic(void);
static atomic_int panic_reported, allow_return;
static int64_t panic_receiver(OresActorI64Heap* heap, uint64_t domain,
                              uint64_t epoch, int64_t message) {
    (void)heap; (void)domain; (void)epoch;
    CHECK(message == 17);
    CHECK(oreslang_source_actor_frame_push());
    oreslang_source_actor_panic();
    atomic_store(&panic_reported, 1);
    wait_bool(&allow_return);
    return 0;
}

static void check_early_panic(void) {
    OresSourceActorId child = oreslang_source_actor_spawn_id(initialize, panic_receiver, 1);
    CHECK(oreslang_source_actor_send_status_id(0, 17) == ORES_NATIVE_SEND_INVALID_REF);
    CHECK(child && oreslang_source_actor_send_status_id(child, 17) == ORES_NATIVE_SEND_ACCEPTED);
    wait_bool(&panic_reported);
    /* The failing handler has not returned and STOP has not run. */
    CHECK(oreslang_source_actor_send_status_id(child, 18) == ORES_NATIVE_SEND_UNHEALTHY);
    CHECK(!oreslang_source_actor_try_send_id(child, 18));
    CHECK(!oreslang_source_actor_test_terminal_notices());
    atomic_store(&allow_return, 1);
    OresSourceActorMessageReceipt receipt = {0};
    for (int i = 0; i < 4000; ++i) {
        CHECK(oreslang_source_actor_message_receipt_id(child, &receipt));
        if (receipt.stop_requested) break;
        struct timespec pause = {0, 1000000};
        nanosleep(&pause, NULL);
    }
    CHECK(receipt.stop_requested && receipt.failed_messages == 1);
    CHECK(receipt.processed_callbacks == 1 && receipt.failure_code == ORES_SOURCE_ACTOR_FAILURE_PANIC);
    CHECK(oreslang_source_actor_send_status_id(child, 19) == ORES_NATIVE_SEND_TERMINATED);
    oreslang_source_actor_join_done_id(child);
    CHECK(oreslang_source_actor_send_status_id(child, 20) == ORES_NATIVE_SEND_INVALID_REF);
    CHECK(oreslang_source_actor_test_terminal_notices() == 1);
    CHECK(oreslang_source_actor_test_panic_notices() == 1);
    CHECK(oreslang_source_actor_test_last_panic_code() == ORES_SOURCE_ACTOR_FAILURE_PANIC);
}

static atomic_int entered, proceed, reported, release_hook;
static int stage;

static void panic_here(void) {
    atomic_store(&entered, 1);
    wait_bool(&proceed);
    oreslang_source_actor_panic();
    oreslang_source_actor_panic(); /* repeated reports cannot double settle */
    atomic_store(&reported, 1);
    wait_bool(&release_hook);
}

static void bad_init(OresActorI64Heap* h, uint64_t d, uint64_t e) {
    CHECK(!ores_actor_i64_heap_field_try_init(h, d, e, 0, 9, 2));
    CHECK(!ores_actor_i64_heap_field_try_init(h, d, e, UINT64_MAX, 9, 0));
    CHECK(ores_actor_i64_heap_field_try_init(h, d, e, 0, 7, 0));
    CHECK(!ores_actor_i64_heap_field_try_init(h, d, e, 0, 9, 1));
    CHECK(ores_actor_i64_heap_field_read(h, d, e, 0) == 7);
    CHECK(!ores_actor_i64_heap_field_try_write(h, d, e, 0, 9));
    panic_here();
}

static int task_body(int64_t* value) {
    if (stage == 1 || stage == 3) panic_here();
    *value = 97;
    return 1; /* panic must override even a nominally successful return */
}

static int64_t task_resume(int64_t value) {
    CHECK(stage == 2 && value == 97);
    panic_here();
    return 98;
}

static void check_callback_panic(int where, int stop_first) {
    stage = where;
    atomic_store(&entered, 0);
    atomic_store(&proceed, 0);
    atomic_store(&reported, 0);
    atomic_store(&release_hook, 0);
    static const OresSourceActorTaskStep step = {ORES_SOURCE_ACTOR_TASK_COOPERATE, 0};
    OresSourceActorId id = where == 3
        ? oreslang_source_actor_spawn_planned_task_id(initialize, task_body, task_resume, 1, &step, 1)
        : where == 0
        ? oreslang_source_actor_spawn_id(bad_init, panic_receiver, 1)
        : oreslang_source_actor_spawn_task_id(initialize, task_body, task_resume, 1);
    CHECK(id);
    if (where) CHECK(oreslang_source_actor_try_send_id(id, 11));
    wait_bool(&entered);
    CHECK(oreslang_source_actor_try_send_id(id, 12));
    /* Handler is parked at a test barrier. Fill DATA, then ensure a panic
     * takes precedence over capacity and CONTROL still reaches the root. */
    if (where == 1 && !stop_first) {
        unsigned queued = 0;
        OresNativeSendStatus status;
        while ((status = oreslang_source_actor_send_status_id(id, 12)) == ORES_NATIVE_SEND_ACCEPTED)
            CHECK(++queued < 1024);
        CHECK(queued && status == ORES_NATIVE_SEND_MAILBOX_FULL);
    }
    if (stop_first) CHECK(oreslang_source_actor_try_request_stop_id(id));
    atomic_store(&proceed, 1);
    wait_bool(&reported);
    CHECK(oreslang_source_actor_send_status_id(id, 13) ==
          (stop_first || !where ? ORES_NATIVE_SEND_TERMINATED : ORES_NATIVE_SEND_UNHEALTHY));
    CHECK(!oreslang_source_actor_try_send_id(id, 13));
    CHECK(!oreslang_source_actor_test_terminal_notices());
    atomic_store(&release_hook, 1);
    if (!where) CHECK(oreslang_source_actor_wait_ready_blocking_id(id)
                      == ORES_SOURCE_ACTOR_STARTUP_TERMINATED_BEFORE_READY);
    OresSourceActorMessageReceipt receipt = {0};
    for (int i = 0; i < 4000; ++i) {
        CHECK(oreslang_source_actor_message_receipt_id(id, &receipt));
        if (receipt.stop_requested && receipt.processed_callbacks == (uint64_t)(where != 0)) break;
        struct timespec pause = {0, 1000000};
        nanosleep(&pause, NULL);
    }
    CHECK(receipt.stop_requested && receipt.successful_messages == 0);
    CHECK(receipt.processed_callbacks == (uint64_t)(where != 0));
    CHECK(receipt.failed_messages == receipt.processed_callbacks);
    CHECK(receipt.failure_code == ORES_SOURCE_ACTOR_FAILURE_PANIC);
    CHECK(!oreslang_source_actor_try_request_stop_id(id));
    if (stop_first) oreslang_source_actor_join_done_id(id);
    else oreslang_source_actor_stop_id(id);
    CHECK(!oreslang_source_actor_try_request_stop_id(id));
    CHECK(oreslang_source_actor_test_terminal_notices() == 1);
    CHECK(oreslang_source_actor_test_panic_notices() == 1);
    CHECK(oreslang_source_actor_test_last_panic_code() == ORES_SOURCE_ACTOR_FAILURE_PANIC);
}

static void field_init(OresActorI64Heap* heap, uint64_t d, uint64_t e) {
    ores_actor_i64_heap_field_init(heap, d, e, 0, 7);
    ores_actor_i64_heap_field_init_mutable(heap, d, e, 1, 21);
}

static int64_t field_handler(OresActorI64Heap* heap, uint64_t d, uint64_t e, int64_t op) {
    CHECK(oreslang_source_actor_frame_push());
    int64_t out = -1;
    if (op == 1) {
        CHECK(!ores_actor_i64_heap_field_try_read(heap, d, e, UINT64_MAX, &out));
        CHECK(out == -1);
    } else if (op == 2) {
        CHECK(!ores_actor_i64_heap_field_try_write(heap, d, e, 0, 999));
        CHECK(ores_actor_i64_heap_field_read(heap, d, e, 0) == 7);
    } else if (op == 3) {
        uint64_t live[3], denied[3] = {7, 8, 9};
        CHECK(!ores_actor_i64_heap_scoped_try_new(heap, d, e - 1, 8, denied));
        CHECK(ores_actor_i64_heap_scoped_try_new(heap, d, e, 17, live));
        CHECK(!ores_actor_i64_heap_scoped_try_new(heap, d, e, 99, denied));
        CHECK(denied[0] == 7 && denied[1] == 8 && denied[2] == 9);
        ores_actor_i64_heap_scoped_drop(heap, d, e, live);
        CHECK(!live[0] && !live[1] && !live[2]);
    } else {
        CHECK(!ores_actor_i64_heap_field_try_read(heap, d + 1, e, 1, &out));
        CHECK(!ores_actor_i64_heap_field_try_write(heap, d, e - 1, 1, 999));
        CHECK(ores_actor_i64_heap_field_try_read(heap, d, e, 1, &out) && out == 21);
        CHECK(ores_actor_i64_heap_field_try_write(heap, d, e, 1, out * 2));
        CHECK(ores_actor_i64_heap_field_try_read(heap, d, e, 1, &out));
        CHECK(oreslang_source_actor_frame_pop());
        return out;
    }
    oreslang_source_actor_panic();
    return 0;
}

static void check_field_panic(int op) {
    OresSourceActorId child = oreslang_source_actor_spawn_id(field_init, field_handler, 3);
    OresSourceActorId peer = oreslang_source_actor_spawn_id(field_init, field_handler, 2);
    CHECK(oreslang_source_actor_try_send_id(child, op));
    for (int pass = 0; pass < 2; ++pass) {
        OresSourceActorMessageReceipt r = {0};
        for (int i = 0; i < 4000; ++i) {
            CHECK(oreslang_source_actor_message_receipt_id(pass ? peer : child, &r));
            if (pass ? r.processed_callbacks != 0 : r.stop_requested) break;
            struct timespec ts = {0, 1000000};
            nanosleep(&ts, NULL);
        }
        if (!pass) {
            CHECK(r.stop_requested && r.failed_messages == 1 && !r.successful_messages);
            CHECK(r.failure_code == ORES_SOURCE_ACTOR_FAILURE_PANIC);
            CHECK(!oreslang_source_actor_try_send_id(child, 42));
            CHECK(oreslang_source_actor_try_send_id(peer, 42));
        } else {
            CHECK(r.successful_messages == 1 && !r.failed_messages && r.last_success_result == 42);
        }
    }
    oreslang_source_actor_join_done_id(child);
    oreslang_source_actor_stop_id(peer);
    CHECK(oreslang_source_actor_test_panic_notices() == 1);
    CHECK(oreslang_source_actor_test_stopped_notices() == 1);
}

int main(void) {
    check_field_panic(1);
    check_field_panic(2);
    check_field_panic(3);
    for (int where = 0; where < 4; ++where)
        for (int stop_first = 0; stop_first <= 1; ++stop_first)
            check_callback_panic(where, stop_first);
    check_early_panic();
    atomic_init(&a_first, 0);
    atomic_init(&a_failed, 0);
    atomic_init(&b_finished, 0);
    void* a = oreslang_source_actor_spawn(initialize, receiver_a, 1);
    void* b = oreslang_source_actor_spawn(initialize, receiver_b, 1);
    CHECK(a && b);
    CHECK(oreslang_source_actor_try_send(a, 9));
    CHECK(oreslang_source_actor_try_send(a, 7));
    CHECK(oreslang_source_actor_try_send(b, 42));
    wait_bool(&a_first);
    wait_bool(&a_failed);
    wait_bool(&b_finished);
    OresSourceActorMessageReceipt first = {0}, sibling = {0};
    for (int i = 0; i < 4000; ++i) {
        CHECK(oreslang_source_actor_message_receipt(a, &first));
        CHECK(oreslang_source_actor_message_receipt(b, &sibling));
        if (first.processed_callbacks == 2 && sibling.processed_callbacks == 1
            && first.stop_requested) break;
        struct timespec t = {0, 1000000};
        nanosleep(&t, NULL);
    }
    CHECK(first.processed_callbacks == 2);
    CHECK(first.successful_messages == 1 && first.failed_messages == 1);
    CHECK(first.last_success_result == 9);
    CHECK(first.failure_code == ORES_SOURCE_ACTOR_FAILURE_FRAME);
    CHECK(first.stop_requested);
    CHECK(sibling.processed_callbacks == 1);
    CHECK(sibling.successful_messages == 1 && sibling.failed_messages == 0);
    CHECK(sibling.last_success_result == 42 && sibling.failure_code == 0);
    CHECK(!oreslang_source_actor_try_send(a, 999));

    /* A self-sealed due to frame failure. This trusted-host JOIN must not
     * have to request a second STOP to obtain physical DONE and finalization. */
    oreslang_source_actor_join_done(a);
    /* B is healthy; normal stop is still distinct from a failure. */
    oreslang_source_actor_stop(b);
    CHECK(oreslang_source_actor_test_terminal_notices() == 2);
    CHECK(oreslang_source_actor_test_panic_notices() == 1);
    CHECK(oreslang_source_actor_test_stopped_notices() == 1);
    CHECK(oreslang_source_actor_test_last_panic_code() == ORES_SOURCE_ACTOR_FAILURE_FRAME);
    puts("SOURCE_ACTOR_FAILURE_SUPERVISOR_PASS A=failed_1_success_1_last_9 B=42 notices=2 finalized=2");
    return 0;
}
