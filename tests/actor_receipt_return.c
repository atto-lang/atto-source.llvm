/* Host regression. Compile this translation unit alone, with assertions enabled. */
#include "../runtime/actor_runtime.c"
#include <assert.h>
#include <signal.h>
#include <sys/wait.h>
#include <sched.h>

static pthread_barrier_t barrier;

void atto_actor_init(int32_t type) { assert(type == 1); }

void atto_actor_receive(int32_t type, int64_t value, int64_t sequence) {
    assert(type == 1 && value == 42 && sequence == 0);
    pthread_barrier_wait(&barrier);
    pthread_barrier_wait(&barrier);
}

static void missing_receipt_must_abort(int completion) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        Actor actor = {0};
        if (completion)
            advance_receipt_locked(&actor, 1, ATTO_TICKET_STARTED, ATTO_TICKET_PROCESSED);
        else
            advance_receipt_locked(&actor, 1, ATTO_TICKET_ADMITTED, ATTO_TICKET_STARTED);
        _exit(1);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}

int main(void) {
    alarm(15);
    missing_receipt_must_abort(0);
    missing_receipt_must_abort(1);
    assert(pthread_barrier_init(&barrier, NULL, 2) == 0);
    int32_t ref = atto_host_actor_spawn_scoped(1, 7);
    assert(ref > 0);
    atto_host_receipt_route_v1 route = {1, 7, 1, (uint64_t)ref,
        (uint32_t)ref >> 16, 1, 1, 1, 1};
    uint64_t ticket;
    assert(atto_host_actor_send_ticket(ref, 42, &route, &ticket) == 0);
    pthread_barrier_wait(&barrier);
    atto_host_ticket_state_v1 state;
    assert(atto_host_actor_ticket_snapshot(ref, ticket, &route, &state) == 0);
    assert(state == ATTO_TICKET_STARTED);
    assert(atto_host_actor_ticket_release(ref, ticket, &route) == -1);
    pthread_barrier_wait(&barrier);
    do {
        sched_yield();
        assert(atto_host_actor_ticket_snapshot(ref, ticket, &route, &state) == 0);
    } while (state == ATTO_TICKET_STARTED);
    assert(state == ATTO_TICKET_PROCESSED);
    atto_host_receipt_route_v1 stale = route;
    stale.placement_epoch++;
    assert(atto_host_actor_ticket_release(ref, ticket, &stale) == -1);
    assert(atto_host_actor_ticket_release(ref, ticket, &route) == 0);
    assert(atto_host_actor_ticket_release(ref, ticket, &route) == -1);
    atto_actor_finish();
    assert(pthread_barrier_destroy(&barrier) == 0);
    puts("PASS receipt transitions, physical return, stale and duplicate release");
}
