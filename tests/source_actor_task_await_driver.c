#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/SourceActorBootstrap.h"
#include "oreslang/runtime/NativeOresVM.h"
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"

#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sched.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* Observe actual linker-resolved obligation ABI calls from production source.
 * Successful admission must block frame pop until the exact pin is settled. */
static atomic_uint pin_acquires, pin_releases;
/* Independent test-only history of actual successful PIN calls. Compare all
 * identity fields, not object addresses, padding, or aggregate counts.
 * The observer lock never covers a production retain/release call. */
enum { MAX_OBSERVED_PINS = 128 };
static pthread_mutex_t observed_pin_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    OresLogicalFrameObligationV1 identity;
    int released;
} observed_pins[MAX_OBSERVED_PINS];
static unsigned observed_pin_count, observed_settled;
static int same_pin(OresLogicalFrameObligationV1 a, OresLogicalFrameObligationV1 b) {
    return a.ticket == b.ticket && a.kind == b.kind &&
        a.frame.depth == b.frame.depth && a.frame.generation == b.frame.generation &&
        a.frame.turn.owner == b.frame.turn.owner &&
        a.frame.turn.incarnation == b.frame.turn.incarnation &&
        a.frame.turn.domain == b.frame.turn.domain &&
        a.frame.turn.slot == b.frame.turn.slot &&
        a.frame.turn.generation == b.frame.turn.generation;
}
static void observe_pin_acquire(OresLogicalFrameObligationV1 ticket) {
    assert(!pthread_mutex_lock(&observed_pin_lock));
    assert(observed_pin_count < MAX_OBSERVED_PINS);
    for (unsigned i = 0; i < observed_pin_count; ++i)
        assert(!same_pin(observed_pins[i].identity, ticket));
    observed_pins[observed_pin_count++].identity = ticket;
    assert(!pthread_mutex_unlock(&observed_pin_lock));
}
static void observe_pin_release(OresLogicalFrameObligationV1 ticket) {
    assert(!pthread_mutex_lock(&observed_pin_lock));
    unsigned matches = 0;
    for (unsigned i = 0; i < observed_pin_count; ++i) {
        if (!same_pin(observed_pins[i].identity, ticket)) continue;
        assert(!observed_pins[i].released);
        observed_pins[i].released = 1;
        ++matches;
    }
    assert(matches == 1);
    ++observed_settled;
    assert(!pthread_mutex_unlock(&observed_pin_lock));
}

static unsigned outstanding_actor_pins(OresSourceActorId actor) {
    unsigned count = 0;
    assert(!pthread_mutex_lock(&observed_pin_lock));
    for (unsigned i = 0; i < observed_pin_count; ++i) {
        if (observed_pins[i].identity.frame.turn.owner == actor && !observed_pins[i].released)
            ++count;
    }
    assert(!pthread_mutex_unlock(&observed_pin_lock));
    return count;
}

static int take_failpoint(int stage);
int __real_ores_logical_frames_v1_retain(OresNativeActorLogicalFramesV1*,
    OresLogicalFrameV1,OresLogicalFrameObligationKindV1,OresLogicalFrameObligationV1*);
int __real_ores_logical_frames_v1_release(OresNativeActorLogicalFramesV1*,
    OresLogicalFrameObligationV1);
int __wrap_ores_logical_frames_v1_retain(OresNativeActorLogicalFramesV1* s,
    OresLogicalFrameV1 f,OresLogicalFrameObligationKindV1 kind,OresLogicalFrameObligationV1* out) {
    if(take_failpoint(6))return 0;
    int ok=__real_ores_logical_frames_v1_retain(s,f,kind,out);
    if(ok && kind==ORES_LOGICAL_FRAME_PIN_V1) {
        assert(out->ticket);
        assert(!ores_logical_frames_v1_pop(s,f));
        observe_pin_acquire(*out);
        atomic_fetch_add(&pin_acquires,1);
    }
    return ok;
}
int __wrap_ores_logical_frames_v1_release(OresNativeActorLogicalFramesV1* s,
    OresLogicalFrameObligationV1 ticket) {
    int ok=__real_ores_logical_frames_v1_release(s,ticket);
    if(ok && ticket.kind==ORES_LOGICAL_FRAME_PIN_V1) {
        assert(!__real_ores_logical_frames_v1_release(s,ticket));
        observe_pin_release(ticket);
        atomic_fetch_add(&pin_releases,1);
    }
    return ok;
}

/* Fail only an explicitly armed admission boundary. All other calls use
 * the real VM. The baseline guests run unmodified before the fault cases. */
static atomic_int fail_stage, injected, rollback_bodies, rollback_resumes;
static int take_failpoint(int stage) {
    int expected=stage;
    if(!atomic_compare_exchange_strong(&fail_stage,&expected,0))return 0;
    atomic_fetch_add(&injected,1);
    return 1;
}
int __real_ores_logical_frames_v1_begin(OresNativeActorLogicalFramesV1*,uint64_t,uint64_t,OresLogicalTurnV1*);
int __wrap_ores_logical_frames_v1_begin(OresNativeActorLogicalFramesV1* s,uint64_t owner,uint64_t incarnation,OresLogicalTurnV1* out) {
    if(take_failpoint(4))return 0;
    return __real_ores_logical_frames_v1_begin(s,owner,incarnation,out);
}
int __real_ores_logical_frames_v1_push(OresNativeActorLogicalFramesV1*,OresLogicalTurnV1,OresLogicalFrameV1*);
int __wrap_ores_logical_frames_v1_push(OresNativeActorLogicalFramesV1* s,OresLogicalTurnV1 t,OresLogicalFrameV1* out) {
    if(take_failpoint(5))return 0;
    return __real_ores_logical_frames_v1_push(s,t,out);
}
int __real_ores_native_vm_actor_reserve_wake(OresNativeVM*,enum OresNativeVMDomain,
    OresNativeActorRef,OresNativeActorRef,uint64_t,uint64_t,uint64_t,uint64_t,OresNativeWakeTicket*);
int __wrap_ores_native_vm_actor_reserve_wake(OresNativeVM* vm,enum OresNativeVMDomain domain,
    OresNativeActorRef producer,OresNativeActorRef target,uint64_t slot,uint64_t generation,
    uint64_t code,uint64_t descriptor,OresNativeWakeTicket* out) {
    if(take_failpoint(1)){*out=(OresNativeWakeTicket){0};return 0;}
    return __real_ores_native_vm_actor_reserve_wake(vm,domain,producer,target,slot,generation,code,descriptor,out);
}
OresNativeTaskAdmissionStatus __real_ores_native_vm_try_schedule_task(
    OresNativeVM*,enum OresNativeVMDomain,OresNativeActorRef,uint64_t);
OresNativeTaskAdmissionStatus __wrap_ores_native_vm_try_schedule_task(
    OresNativeVM* vm,enum OresNativeVMDomain domain,OresNativeActorRef actor,uint64_t handle) {
    if(take_failpoint(2))return ORES_NATIVE_TASK_RESOURCE_EXHAUSTED;
    return __real_ores_native_vm_try_schedule_task(vm,domain,actor,handle);
}
int __real_ores_native_vm_retain_current_data(OresNativeVM*,enum OresNativeVMDomain,OresNativeRetainedDataTicket*);
int __wrap_ores_native_vm_retain_current_data(OresNativeVM* vm,enum OresNativeVMDomain domain,OresNativeRetainedDataTicket* out) {
    if(take_failpoint(3)){*out=(OresNativeRetainedDataTicket){0};return 0;}
    return __real_ores_native_vm_retain_current_data(vm,domain,out);
}
int compiled_source_main(void);
void oreslang_actor_Worker_init(OresActorI64Heap*, uint64_t, uint64_t);
int oreslang_actor_Worker_task_body(int64_t*);
int64_t oreslang_actor_Worker_task_resume(int64_t);
void oreslang_actor_Overflow_init(OresActorI64Heap*, uint64_t, uint64_t);
int oreslang_actor_Overflow_task_body(int64_t*);
int64_t oreslang_actor_Overflow_task_resume(int64_t);
void oreslang_actor_Timed_init(OresActorI64Heap*, uint64_t, uint64_t);
void oreslang_actor_Parked_init(OresActorI64Heap*, uint64_t, uint64_t);
int oreslang_actor_Parked_task_body(int64_t*);

typedef struct {
    OresSourceActorInit init;
    OresSourceActorTaskBody body;
    OresSourceActorTaskResume resume;
    const OresSourceActorTaskStep* steps;
    uint64_t count;
} CompiledPlan;
static CompiledPlan timed_plan, parked_plan;

OresSourceActorId test_capture_compiled_task_plan(OresSourceActorInit init,
        OresSourceActorTaskBody body, OresSourceActorTaskResume resume, uint64_t fields,
        const OresSourceActorTaskStep* steps, uint64_t count) {
    assert(init == oreslang_actor_Timed_init || init == oreslang_actor_Parked_init);
    CompiledPlan* plan = init == oreslang_actor_Timed_init ? &timed_plan : &parked_plan;
    assert(!plan->steps);
    *plan = (CompiledPlan){init, body, resume, steps, count};
    return oreslang_source_actor_spawn_planned_task_id(init, body, resume, fields, steps, count);
}

static atomic_int parked_bodies, parked_resumes;
static atomic_int hold_ready_check, ready_check_entered, release_ready_check, losing_resumes;
static OresNativeVM* held_ready_vm;
static OresNativeWakeTicket held_ready_ticket;

int test_real_actor_is_current_ready_wake(
    OresNativeVM*, enum OresNativeVMDomain, OresNativeWakeTicket);

static void poll(void);

int ores_native_vm_actor_is_current_ready_wake(
        OresNativeVM* vm, enum OresNativeVMDomain domain, OresNativeWakeTicket ticket) {
    if (atomic_exchange(&hold_ready_check, 0)) {
        held_ready_vm = vm;
        held_ready_ticket = ticket;
        atomic_store(&ready_check_entered, 1);
        while (!atomic_load(&release_ready_check)) poll();
    }
    return test_real_actor_is_current_ready_wake(vm, domain, ticket);
}

static int64_t losing_resume(int64_t result) {
    atomic_fetch_add(&losing_resumes, 1);
    return timed_plan.resume(result);
}

static int parked_body(int64_t* result) {
    atomic_fetch_add(&parked_bodies, 1);
    return oreslang_actor_Parked_task_body(result);
}

static int64_t parked_resume(int64_t result) {
    atomic_fetch_add(&parked_resumes, 1);
    return parked_plan.resume(result);
}

static atomic_int slow_task_entered, let_task_retire, slow_resume_calls;

static int delayed_body(int64_t* result) {
    assert(atomic_fetch_add(&slow_task_entered, 1) == 0);
    while (!atomic_load(&let_task_retire)) sched_yield();
    return oreslang_actor_Worker_task_body(result);
}

static int64_t delayed_resume(int64_t result) {
    atomic_fetch_add(&slow_resume_calls, 1);
    return oreslang_actor_Worker_task_resume(result);
}

static int rollback_body(int64_t* result) {
    atomic_fetch_add(&rollback_bodies,1);
    return oreslang_actor_Worker_task_body(result);
}
static int64_t rollback_resume(int64_t result) {
    atomic_fetch_add(&rollback_resumes,1);
    return oreslang_actor_Worker_task_resume(result);
}
static time_t start;
static _Atomic(const char*) wait_context = "compiled actor task";

static void poll(void) {
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    if (now.tv_sec - start >= 10) {
        fprintf(stderr, "timed out waiting for %s\n", atomic_load(&wait_context));
        abort();
    }
    sched_yield();
}

static OresSourceActorMessageReceipt receipt(OresSourceActorId actor) {
    OresSourceActorMessageReceipt result;
    assert(oreslang_source_actor_message_receipt_id(actor, &result));
    return result;
}

static void* join_actor(void* input) {
    oreslang_source_actor_join_done_id(*(OresSourceActorId*)input);
    return NULL;
}

static void tcp_pair(int sockets[2]) {
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in local = {.sin_family = AF_INET};
    assert(inet_pton(AF_INET, "127.0.0.1", &local.sin_addr) == 1);
    assert(!bind(listener, (struct sockaddr*)&local, sizeof(local)));
    assert(!listen(listener, 1));
    socklen_t len = sizeof(local);
    assert(!getsockname(listener, (struct sockaddr*)&local, &len));
    sockets[1] = socket(AF_INET, SOCK_STREAM, 0);
    assert(sockets[1] >= 0);
    assert(!connect(sockets[1], (struct sockaddr*)&local, len));
    sockets[0] = accept(listener, NULL, NULL);
    assert(sockets[0] >= 0);
    const int flags = fcntl(sockets[0], F_GETFL);
    assert(flags >= 0 && !fcntl(sockets[0], F_SETFL, flags | O_NONBLOCK));
    assert(!close(listener));
}

static void await_result(OresSourceActorId actor, uint64_t count, int64_t expected) {
    OresSourceActorMessageReceipt seen;
    do { poll(); seen = receipt(actor); } while (seen.processed_callbacks < count);
    assert(seen.successful_messages == count && !seen.failed_messages);
    assert(seen.last_success_result == expected);
}

static void stop_and_observe(OresSourceActorId actor) {
    const uint64_t prior = oreslang_source_actor_test_stopped_notices();
    oreslang_source_actor_stop_id(actor);
    while (oreslang_source_actor_test_stopped_notices() == prior) poll();
    assert(oreslang_source_actor_test_stopped_notices() == prior + 1);
}

extern OresSourceActorId oreslang_actor_TcpReader_spawn_host_read(int fd);
extern OresSourceActorId oreslang_actor_TcpDeadline_spawn_host_read(int fd);
extern OresSourceActorId oreslang_actor_TcpTransform_spawn_host_read(int fd);
extern OresSourceActorId oreslang_actor_TcpOverflow_spawn_host_read(int fd);

static void test_host_socket_actor(void) {
    atomic_store(&wait_context, "TCP data");
    int sockets[2];
    tcp_pair(sockets);
    assert(!oreslang_actor_TcpReader_spawn_host_read(-1));
    OresSourceActorId reader = oreslang_actor_TcpReader_spawn_host_read(sockets[0]);
    assert(reader);
    assert(!oreslang_actor_TcpReader_spawn_host_read(sockets[0]));
    OresSourceActorId peer = oreslang_source_actor_spawn_planned_task_id(
        timed_plan.init, timed_plan.body, timed_plan.resume, 1, timed_plan.steps, timed_plan.count);
    assert(oreslang_source_actor_try_send_id(reader, 1));
    while (!oreslang_source_actor_test_io_arms(reader)) poll();
    assert(outstanding_actor_pins(reader) == 1);
    assert(oreslang_source_actor_try_send_id(peer, 1));
    await_result(peer, 1, 42);
    assert(!receipt(reader).processed_callbacks);
    assert(write(sockets[1], "*", 1) == 1);
    await_result(reader, 1, 42);
    atomic_store(&wait_context, "TCP reader STOP notice");
    stop_and_observe(reader);

    atomic_store(&wait_context, "TCP deadline");
    reader = oreslang_actor_TcpDeadline_spawn_host_read(sockets[0]);
    assert(reader && oreslang_source_actor_try_send_id(reader, 1));
    await_result(reader, 1, -1);
    assert(oreslang_source_actor_test_io_arms(reader) == 1);
    atomic_store(&wait_context, "TCP deadline actor STOP notice");
    stop_and_observe(reader);

    atomic_store(&wait_context, "revoked TCP READY with scalar continuation");
    atomic_store(&ready_check_entered, 0);
    atomic_store(&release_ready_check, 0);
    reader = oreslang_actor_TcpTransform_spawn_host_read(sockets[0]);
    assert(reader && oreslang_source_actor_try_send_id(reader, 1));
    while (!oreslang_source_actor_test_io_arms(reader)) poll();
    atomic_store(&hold_ready_check, 1);
    assert(write(sockets[1], "x", 1) == 1);
    while (!atomic_load(&ready_check_entered)) poll();
    OresNativeVM* old_vm = held_ready_vm;
    const OresNativeWakeTicket old_ticket = held_ready_ticket;
    assert(oreslang_source_actor_try_request_stop_id(reader));
    const uint64_t prior = oreslang_source_actor_test_stopped_notices();
    pthread_t joiner;
    assert(!pthread_create(&joiner, NULL, join_actor, &reader));
    while (!oreslang_source_actor_test_join_claimed(reader)) poll();
    assert(oreslang_source_actor_try_send_id(peer, 2));
    await_result(peer, 2, 42);
    assert(oreslang_source_actor_test_stopped_notices() == prior);
    assert(outstanding_actor_pins(reader) == 1);
    atomic_store(&release_ready_check, 1);
    assert(!pthread_join(joiner, NULL));
    while (oreslang_source_actor_test_stopped_notices() == prior) poll();
    assert(oreslang_source_actor_test_stopped_notices() == prior + 1);
    assert(outstanding_actor_pins(reader) == 0);
    unsigned char byte = 0;
    assert(read(sockets[0], &byte, 1) == 1 && byte == 'x');
    assert(!oreslang_source_actor_try_send_id(reader, 3));
    // The independently live peer keeps this exact VM alight through
    // retirement, so replay is tested inside the original scheduler domain.
    assert(ores_native_vm_actor_publish_wake(old_vm, ORES_NATIVE_VM_MAIN,
        old_ticket, ORES_NATIVE_WAKE_READY) == ORES_NATIVE_WAKE_INVALID);

    reader = oreslang_actor_TcpReader_spawn_host_read(sockets[0]);
    assert(reader && oreslang_source_actor_try_send_id(reader, 1));
    while (!oreslang_source_actor_test_io_arms(reader)) poll();
    assert(ores_native_vm_actor_publish_wake(old_vm, ORES_NATIVE_VM_MAIN,
        old_ticket, ORES_NATIVE_WAKE_READY) == ORES_NATIVE_WAKE_INVALID);
    assert(!receipt(reader).processed_callbacks && outstanding_actor_pins(reader) == 1);
    atomic_store(&wait_context, "TCP EOF");
    assert(!shutdown(sockets[1], SHUT_WR));
    await_result(reader, 1, -2);
    stop_and_observe(reader);
    assert(!close(sockets[0]) && !close(sockets[1]));

    atomic_store(&wait_context, "TCP scalar post-await continuation");
    // Timed has spent its two lifetime frame credits. Admit a fresh actor
    // before retiring the replay witness, keeping the VM live throughout.
    OresSourceActorId replay_peer = peer;
    peer = oreslang_source_actor_spawn_planned_task_id(
        timed_plan.init, timed_plan.body, timed_plan.resume, 1, timed_plan.steps, timed_plan.count);
    assert(peer);
    stop_and_observe(replay_peer);
    tcp_pair(sockets);
    reader = oreslang_actor_TcpTransform_spawn_host_read(sockets[0]);
    assert(reader && oreslang_source_actor_try_send_id(reader, 1));
    while (!oreslang_source_actor_test_io_arms(reader)) poll();
    assert(outstanding_actor_pins(reader) == 1);
    assert(oreslang_source_actor_try_send_id(peer, 1));
    await_result(peer, 1, 42);
    assert(!receipt(reader).processed_callbacks);
    assert(write(sockets[1], ")", 1) == 1);
    await_result(reader, 1, 42);
    assert(oreslang_source_actor_try_send_id(reader, 2));
    assert(write(sockets[1], "A", 1) == 1);
    await_result(reader, 2, 66);
    stop_and_observe(reader);

    atomic_store(&wait_context, "TCP post-await checked overflow");
    reader = oreslang_actor_TcpOverflow_spawn_host_read(sockets[0]);
    const uint64_t prior_panics = oreslang_source_actor_test_panic_notices();
    assert(reader && oreslang_source_actor_try_send_id(reader, 1));
    while (!oreslang_source_actor_test_io_arms(reader)) poll();
    assert(outstanding_actor_pins(reader) == 1);
    assert(write(sockets[1], "!", 1) == 1);
    while (!receipt(reader).stop_requested) poll();
    const OresSourceActorMessageReceipt failed = receipt(reader);
    assert(failed.processed_callbacks == 1 && failed.failed_messages == 1);
    assert(!failed.successful_messages && failed.failure_code == ORES_SOURCE_ACTOR_FAILURE_PANIC);
    assert(oreslang_source_actor_test_panic_notices() == prior_panics);
    oreslang_source_actor_join_done_id(reader);
    while (oreslang_source_actor_test_panic_notices() == prior_panics) poll();
    assert(oreslang_source_actor_test_panic_notices() == prior_panics + 1);
    assert(oreslang_source_actor_test_last_panic_code() == ORES_SOURCE_ACTOR_FAILURE_PANIC);
    assert(!outstanding_actor_pins(reader));
    oreslang_source_actor_stop_id(peer);
    assert(!close(sockets[0]) && !close(sockets[1]));
    puts("COMPILED_ACTOR_TCP_POST_AWAIT_SCALAR_PASS");
    puts("COMPILED_ACTOR_TCP_DEADLINE_STOP_PASS");
    puts("COMPILED_ACTOR_TCP_RETIRED_TICKET_REPLAY_PASS");
    atomic_store(&wait_context, "compiled actor task");
}

extern void oreslang_actor_NoFrame_init(OresActorI64Heap*, uint64_t, uint64_t);
extern int oreslang_actor_NoFrame_task_body(int64_t*);
extern int64_t oreslang_actor_NoFrame_task_resume(int64_t);

static void check_quota_failure(OresSourceActorId id, uint64_t completed) {
    unsigned acquired = atomic_load(&pin_acquires);
    unsigned released = atomic_load(&pin_releases);
    assert(oreslang_source_actor_try_send_id(id, 99));
    while (!receipt(id).stop_requested) poll();
    OresSourceActorMessageReceipt r = receipt(id);
    assert(r.processed_callbacks == completed + 1 && r.failed_messages == 1);
    assert(r.successful_messages == completed && r.failure_code == ORES_SOURCE_ACTOR_FAILURE_FRAME);
    assert(r.last_success_result == (completed ? 42 : 0));
    assert(oreslang_source_actor_test_timer_arms(id) == 2 * completed);
    assert(oreslang_source_actor_send_status_id(id, 1) == ORES_NATIVE_SEND_TERMINATED);
    oreslang_source_actor_join_done_id(id);
    assert(oreslang_source_actor_send_status_id(id, 1) == ORES_NATIVE_SEND_INVALID_REF);
    assert(atomic_load(&pin_acquires) == acquired && atomic_load(&pin_releases) == released);
}

static void check_suspended_budget(void) {
    OresSourceActorId peer = oreslang_source_actor_spawn_planned_task_id(
        timed_plan.init, timed_plan.body, timed_plan.resume, 1, timed_plan.steps, timed_plan.count);
    OresSourceActorId empty = oreslang_source_actor_spawn_task_id(
        oreslang_actor_NoFrame_init, oreslang_actor_NoFrame_task_body,
        oreslang_actor_NoFrame_task_resume, 1);
    OresSourceActorId limited = oreslang_source_actor_spawn_planned_task_id(
        timed_plan.init, timed_plan.body, timed_plan.resume, 1, timed_plan.steps, timed_plan.count);
    check_quota_failure(empty, 0);
    unsigned before = atomic_load(&pin_acquires);
    for (unsigned i = 1; i <= 2; ++i) {
        assert(oreslang_source_actor_try_send_id(limited, i));
        while (receipt(limited).processed_callbacks < i) poll();
        assert(receipt(limited).successful_messages == i);
    }
    assert(atomic_load(&pin_acquires) == before + 2);
    check_quota_failure(limited, 2);
    while (oreslang_source_actor_test_terminal_notices() < 2) poll();
    assert(oreslang_source_actor_test_panic_notices() == 2);
    assert(oreslang_source_actor_test_last_panic_code() == ORES_SOURCE_ACTOR_FAILURE_FRAME);
    assert(oreslang_source_actor_try_send_id(peer, 3));
    while (!receipt(peer).processed_callbacks) poll();
    assert(receipt(peer).successful_messages == 1 && receipt(peer).last_success_result == 42);
    oreslang_source_actor_stop_id(peer);
    assert(oreslang_source_actor_test_stopped_notices() == 1);
    assert(oreslang_source_actor_test_terminal_notices() == 3);
    puts("SUSPENDED_FRAME_BUDGET_PASS frames=2 timers=4 denied_pins=0 peer=42");
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* Exercise the actual compiler-driven spawn/send/stop entry as well. */
    assert(compiled_source_main() == 42);

    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    start = now.tv_sec;
    assert(timed_plan.count == 3 && timed_plan.steps[0].kind == ORES_SOURCE_ACTOR_TASK_SLEEP);
    assert(timed_plan.steps[0].delay_ns == 0);
    assert(timed_plan.steps[1].kind == ORES_SOURCE_ACTOR_TASK_COOPERATE);
    assert(timed_plan.steps[2].kind == ORES_SOURCE_ACTOR_TASK_SLEEP);
    assert(timed_plan.steps[2].delay_ns == 1000000);
    assert(parked_plan.count == 1 && parked_plan.steps[0].delay_ns == UINT64_C(30000000000));
    OresSourceActorId parked = oreslang_source_actor_spawn_planned_task_id(
        parked_plan.init, parked_body, parked_resume, 1, parked_plan.steps, parked_plan.count);
    OresSourceActorId timed = oreslang_source_actor_spawn_planned_task_id(
        timed_plan.init, timed_plan.body, timed_plan.resume, 1, timed_plan.steps, timed_plan.count);
    assert(oreslang_source_actor_try_send_id(parked, 1));
    while (oreslang_source_actor_test_timer_arms(parked) != 1) poll();
    assert(oreslang_source_actor_try_send_id(parked, 2));
    assert(oreslang_source_actor_try_send_id(timed, 1));
    assert(oreslang_source_actor_try_send_id(timed, 2));
    while (receipt(timed).processed_callbacks < 2) poll();
    assert(oreslang_source_actor_test_timer_arms(timed) == 4);
    OresSourceActorMessageReceipt timed_done = receipt(timed);
    assert(timed_done.successful_messages == 2 && timed_done.last_success_result == 42);
    assert(!receipt(parked).processed_callbacks);
    assert(oreslang_source_actor_try_request_stop_id(parked));
    oreslang_source_actor_join_done_id(parked);
    poll(); /* Join must finish well before the outstanding 30-second timer. */
    assert(!atomic_load(&parked_bodies) && !atomic_load(&parked_resumes));
    oreslang_source_actor_stop_id(timed);
    puts("compiled actor timer, cooperation and STOP verified");
    check_suspended_budget();

    /* The parent WAKE has an active physical turn. Force STOP to win at
     * the READY authority check, then let cleanup claim the parked frame. */
    atomic_store(&hold_ready_check, 1);
    OresSourceActorId losing = oreslang_source_actor_spawn_planned_task_id(
        timed_plan.init, timed_plan.body, losing_resume, 1, timed_plan.steps, timed_plan.count);
    assert(oreslang_source_actor_try_send_id(losing, 1));
    while (!atomic_load(&ready_check_entered)) poll();
    assert(oreslang_source_actor_test_timer_arms(losing) == 2);
    assert(oreslang_source_actor_try_request_stop_id(losing));
    assert(!oreslang_source_actor_try_send_id(losing, 2));
    const uint64_t notices_before = oreslang_source_actor_test_stopped_notices();
    pthread_t joiner;
    assert(!pthread_create(&joiner, NULL, join_actor, &losing));
    while (!oreslang_source_actor_test_join_claimed(losing)) poll();
    OresSourceActorId peer = oreslang_source_actor_spawn_planned_task_id(
        timed_plan.init, timed_plan.body, timed_plan.resume, 1, timed_plan.steps, timed_plan.count);
    assert(peer != losing);
    assert(oreslang_source_actor_try_send_id(peer, 1));
    while (receipt(peer).processed_callbacks < 1) poll();
    assert(receipt(peer).successful_messages == 1);
    assert(receipt(peer).last_success_result == 42);
    assert(receipt(losing).stop_requested && !receipt(losing).processed_callbacks);
    assert(oreslang_source_actor_test_stopped_notices() == notices_before);
    atomic_store(&release_ready_check, 1);
    assert(!pthread_join(joiner, NULL));
    while (oreslang_source_actor_test_stopped_notices() == notices_before) poll();
    assert(oreslang_source_actor_test_stopped_notices() == notices_before + 1);
    assert(!atomic_load(&losing_resumes));
    assert(!oreslang_source_actor_try_send_id(losing, 3));
    assert(!oreslang_source_actor_try_request_stop_id(losing));
    oreslang_source_actor_stop_id(peer);
    puts("COMPILED_TASK_STOP_PEER_PASS");
    puts("compiled actor revoked WAKE cleanup verified");
    test_host_socket_actor();

    const OresSourceActorId slow = oreslang_source_actor_spawn_task_id(
        oreslang_actor_Worker_init, delayed_body, delayed_resume, 1);
    const OresSourceActorId fast = oreslang_source_actor_spawn_task_id(
        oreslang_actor_Worker_init, oreslang_actor_Worker_task_body,
        oreslang_actor_Worker_task_resume, 1);
    const OresSourceActorId overflow = oreslang_source_actor_spawn_task_id(
        oreslang_actor_Overflow_init, oreslang_actor_Overflow_task_body,
        oreslang_actor_Overflow_task_resume, 1);
    assert(oreslang_source_actor_try_send_id(slow, 1));
    while (!atomic_load(&slow_task_entered)) poll();
    assert(oreslang_source_actor_try_send_id(slow, 2));
    assert(oreslang_source_actor_try_send_id(fast, 3));
    assert(oreslang_source_actor_try_send_id(fast, 4));
    assert(oreslang_source_actor_try_send_id(overflow, 5));
    while (receipt(fast).processed_callbacks < 2 || !receipt(overflow).stop_requested) poll();
    const OresSourceActorMessageReceipt completed = receipt(fast);
    assert(completed.successful_messages == 2 && completed.last_success_result == 42);
    assert(!completed.failed_messages);
    const OresSourceActorMessageReceipt failure = receipt(overflow);
    assert(failure.processed_callbacks == 1 && failure.failed_messages == 1);
    assert(!failure.successful_messages && failure.failure_code == ORES_SOURCE_ACTOR_FAILURE_TASK);
    assert(!receipt(slow).processed_callbacks);
    assert(atomic_load(&slow_resume_calls) == 0);

    assert(oreslang_source_actor_try_request_stop_id(slow));
    atomic_store(&let_task_retire, 1);
    oreslang_source_actor_join_done_id(slow);
    assert(atomic_load(&slow_resume_calls) == 0);
    oreslang_source_actor_join_done_id(overflow);
    while (!oreslang_source_actor_test_panic_notices()) poll();
    assert(oreslang_source_actor_test_panic_notices() == 1);
    assert(oreslang_source_actor_test_last_panic_code() == ORES_SOURCE_ACTOR_FAILURE_TASK);
    /* All baseline tasks have settled; keep fast alive to retain the group.
     * Inject denial after pin acquisition, after wake reservation and after
     * TASK enqueue but before retained DATA publication, respectively.
     * Stages 4..6 deny turn creation, frame push and pin acquisition. */
    for(int stage=1;stage<=6;++stage){
        unsigned before_a=atomic_load(&pin_acquires), before_r=atomic_load(&pin_releases);
        OresSourceActorId rollback=oreslang_source_actor_spawn_task_id(
            oreslang_actor_Worker_init,rollback_body,rollback_resume,1);
        assert(clock_gettime(CLOCK_MONOTONIC,&now)==0);start=now.tv_sec;
        atomic_store(&fail_stage,stage);
        assert(oreslang_source_actor_try_send_id(rollback,1));
        /* Supervisor publication follows physical join/finalization, not
         * merely logical STOP. Wait for the message receipt and self-seal,
         * join, then require exactly one typed terminal notice. */
        while(!receipt(rollback).stop_requested)poll();
        OresSourceActorMessageReceipt failed=receipt(rollback);
        assert(failed.processed_callbacks==1 && failed.failed_messages==1);
        assert(!failed.successful_messages && failed.failure_code==ORES_SOURCE_ACTOR_FAILURE_FRAME);
        assert(oreslang_source_actor_test_panic_notices()==(unsigned)stage);
        oreslang_source_actor_join_done_id(rollback);
        while(oreslang_source_actor_test_panic_notices()<(unsigned)(stage+1))poll();
        assert(oreslang_source_actor_test_panic_notices()==(unsigned)(stage+1));
        assert(oreslang_source_actor_test_last_panic_code()==ORES_SOURCE_ACTOR_FAILURE_FRAME);
        poll();
        assert(!atomic_load(&fail_stage)&&atomic_load(&injected)==stage);
        unsigned expected_pin=stage<=3?1u:0u;
        assert(atomic_load(&pin_acquires)==before_a+expected_pin);
        assert(atomic_load(&pin_releases)==before_r+expected_pin);
        assert(!atomic_load(&rollback_bodies)&&!atomic_load(&rollback_resumes));
    }
    puts("COMPILED_TASK_ROLLBACK_PASS stages=6");
    /* Retain the live group while repeatedly creating and retiring distinct
     * compiler-generated workers. Every admitted message owes its own pin. */
    unsigned cohort_pins=0;
    for(unsigned round=0;round<8;++round){
        OresSourceActorId cohort[3];
        unsigned before_a=atomic_load(&pin_acquires),before_r=atomic_load(&pin_releases);
        assert(clock_gettime(CLOCK_MONOTONIC,&now)==0);start=now.tv_sec;
        for(unsigned i=0;i<3;++i){
            cohort[i]=oreslang_source_actor_spawn_task_id(
                oreslang_actor_Worker_init,oreslang_actor_Worker_task_body,
                oreslang_actor_Worker_task_resume,1);
            assert(oreslang_source_actor_try_send_id(cohort[i],1));
            assert(oreslang_source_actor_try_send_id(cohort[i],2));
        }
        for(unsigned i=0;i<3;++i){
            while(receipt(cohort[i]).processed_callbacks<2)poll();
            OresSourceActorMessageReceipt done=receipt(cohort[i]);
            assert(done.successful_messages==2 && !done.failed_messages && done.last_success_result==42);
        }
        for(unsigned i=0;i<3;++i){
            unsigned j=(round+i)%3;
            oreslang_source_actor_stop_id(cohort[j]);
            assert(!oreslang_source_actor_message_receipt_id(cohort[j],&(OresSourceActorMessageReceipt){0}));
        }
        assert(atomic_load(&pin_acquires)==before_a+6);
        assert(atomic_load(&pin_releases)==before_r+6);
        cohort_pins+=6;
    }
    printf("COMPILED_TASK_COHORT_REUSE_PASS actors=24 pins=%u\n",cohort_pins);

    oreslang_source_actor_stop_id(fast);
    assert(!oreslang_source_actor_message_receipt_id(slow, &(OresSourceActorMessageReceipt){0}));
    unsigned acquired=atomic_load(&pin_acquires), released=atomic_load(&pin_releases);
    assert(acquired>=7 && acquired==released);
    printf("COMPILED_TASK_FRAME_PIN_PASS acquired=%u released=%u\n",acquired,released);
    assert(!pthread_mutex_lock(&observed_pin_lock));
    assert(observed_pin_count == acquired && observed_settled == released);
    for (unsigned i = 0; i < observed_pin_count; ++i)
        assert(observed_pins[i].released);
    printf("COMPILED_TASK_AFFINE_PIN_PASS unique=%u settled=%u outstanding=0\n",
           observed_pin_count, observed_settled);
    assert(!pthread_mutex_unlock(&observed_pin_lock));
    puts("compiled actor TASK/WAKE verified");
    return 0;
}
