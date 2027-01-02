// Turns that do not hold a thread: ores_vm_c_start, and the queue that gets their ends.
#include "guests.h"
#include "oreslang/runtime/TenantVmCApi.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#if defined(TENANT_VM_INTERRUPTS_DEFERRED) // nothing could end a spin that makes no calls
#define SPIN_OP FAULT_SPIN_IN_HOST_CALLS
#else
#define SPIN_OP FAULT_SPIN
#endif

namespace {
#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                              \
        }                                                                               \
    } while (0)

struct Tenant {
    OresVmCHost* host;
    OresVmCVm* vm;
    std::vector<OresVmCActor*> actors;
    Tenant(OresVmCHost* h, const char* name, std::uint32_t kind, int count) : host(h) {
        std::int32_t status = -1;
        vm = ores_vm_c_open(h, name, &ores_vm_test_module, 60000, &status);
        CHECK(vm && status == ORES_VM_C_OK);
        for (int i = 0; i < count; ++i) {
            actors.push_back(ores_vm_c_spawn(h, vm, kind, &status));
            CHECK(actors.back() && status == ORES_VM_C_OK);
        }
    }
    ~Tenant() {
        for (auto* actor : actors) ores_vm_c_actor_free(actor);
        ores_vm_c_vm_free(vm);
    }
    std::int32_t start(int actor, std::int64_t input, OresVmCQueue* queue, std::uint64_t token) {
        std::uint8_t bytes[sizeof input];
        std::memcpy(bytes, &input, sizeof input);
        return ores_vm_c_start(host, actors[static_cast<std::size_t>(actor)], bytes, sizeof bytes, queue, token);
    }
    void kill() {
        ores_vm_c_kill(host, vm);
        CHECK(ores_vm_c_wait_closed(host, vm) == ORES_VM_C_REASON_HOST_KILL);
    }
};
OresVmCTurnEnd take_one(OresVmCQueue* queue) {
    OresVmCTurnEnd end{};
    CHECK(ores_vm_c_queue_take(queue, &end, 1) == 1);
    return end;
}
void wait_a_moment() { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }

// Thousands of turns are under way, and one thread hears of every one of them exactly once.
void one_thread_for_many_turns(OresVmCHost* host) {
    constexpr int kActors = 200, kStarters = 4, kTurns = 20; // turns per actor, within its mailbox
    Tenant tenant(host, "many", KIND_COUNTER, kActors);
    OresVmCQueue* queue = ores_vm_c_queue_new();
    std::vector<std::thread> starters;
    for (int s = 0; s < kStarters; ++s)
        starters.emplace_back([&, s] {
            for (int turn = 0; turn < kTurns; ++turn)
                for (int actor = s; actor < kActors; actor += kStarters)
                    CHECK(tenant.start(actor, 1, queue, static_cast<std::uint64_t>(actor * kTurns + turn)) == ORES_VM_C_OK);
        });
    std::vector<int> seen(kActors * kTurns);
    for (int got = 0; got < kActors * kTurns;) {
        OresVmCTurnEnd ends[64];
        const std::uint32_t count = ores_vm_c_queue_take(queue, ends, 64);
        CHECK(count >= 1 && count <= 64);
        for (std::uint32_t i = 0; i < count; ++i, ++got) {
            CHECK(ends[i].status == ORES_VM_C_OK && ends[i].reply_length == 8 && ends[i].token < seen.size());
            CHECK(++seen[ends[i].token] == 1);
            // The ends can arrive in any order, but one actor's turns run in the order in which they were started.
            std::int64_t reply;
            std::memcpy(&reply, ends[i].reply, sizeof reply);
            CHECK(ends[i].token % kTurns == static_cast<std::uint64_t>(reply - 1));
            ores_vm_c_turn_end_free(&ends[i]);
        }
    }
    for (auto& starter : starters) starter.join();
    ores_vm_c_queue_free(queue);
    tenant.kill();
}

void a_killed_turn_ends_once(OresVmCHost* host) {
    Tenant spinning(host, "spinning", KIND_FAULT, 1), other(host, "other", KIND_COUNTER, 1);
    OresVmCQueue* queue = ores_vm_c_queue_new();
    CHECK(spinning.start(0, SPIN_OP, queue, 1) == ORES_VM_C_OK); // returns although the turn never does
    CHECK(other.start(0, 5, queue, 2) == ORES_VM_C_OK);
    OresVmCTurnEnd end = take_one(queue);
    CHECK(end.token == 2 && end.status == ORES_VM_C_OK);
    ores_vm_c_turn_end_free(&end);
    spinning.kill();
    end = take_one(queue);
    CHECK(end.token == 1 && end.status == ORES_VM_C_TENANT_FAILED && !end.reply && end.reply_length == 0);
    ores_vm_c_turn_end_free(&end);
    CHECK(spinning.start(0, SPIN_OP, queue, 3) != ORES_VM_C_OK);
    other.kill();
    ores_vm_c_queue_close(queue);
    CHECK(ores_vm_c_queue_take(queue, &end, 1) == 0); // the refused turn got no end
    ores_vm_c_queue_free(queue);
}

void bad_arguments_are_refused(OresVmCHost* host) {
    Tenant tenant(host, "refusals", KIND_COUNTER, 1);
    OresVmCQueue* queue = ores_vm_c_queue_new();
    OresVmCActor* actor = tenant.actors[0];
    const std::uint8_t byte = 0;
    OresVmCTurnEnd end{};
    CHECK(ores_vm_c_start(nullptr, actor, &byte, 1, queue, 0) == ORES_VM_C_INVALID_ARGUMENT);
    CHECK(ores_vm_c_start(host, nullptr, &byte, 1, queue, 0) == ORES_VM_C_INVALID_ARGUMENT);
    CHECK(ores_vm_c_start(host, actor, nullptr, 1, queue, 0) == ORES_VM_C_INVALID_ARGUMENT);
    CHECK(ores_vm_c_start(host, actor, &byte, 1, nullptr, 0) == ORES_VM_C_INVALID_ARGUMENT);
    const std::vector<std::uint8_t> large(1 << 20);
    CHECK(ores_vm_c_start(host, actor, large.data(), 1 << 20, queue, 0) == ORES_VM_C_PAYLOAD_TOO_LARGE);
    CHECK(ores_vm_c_queue_take(nullptr, &end, 1) == 0 && ores_vm_c_queue_take(queue, nullptr, 1) == 0);
    CHECK(ores_vm_c_queue_take(queue, &end, 0) == 0);
    ores_vm_c_turn_end_free(nullptr);
    ores_vm_c_queue_close(nullptr);
    ores_vm_c_queue_free(nullptr);
    CHECK(ores_vm_c_start(host, actor, nullptr, 0, queue, 7) == ORES_VM_C_OK); // the guest refuses an empty one itself
    end = take_one(queue);
    CHECK(end.token == 7 && end.status == ORES_VM_C_GUEST_ERROR);
    ores_vm_c_turn_end_free(&end);
    ores_vm_c_queue_free(queue);
    tenant.kill();
}

// Threads that wait in a closed queue stay until the last turn has ended, and then all leave.
void a_closed_queue_drains(OresVmCHost* host) {
    Tenant tenant(host, "closing", KIND_FAULT, 1);
    OresVmCQueue* queue = ores_vm_c_queue_new();
    CHECK(tenant.start(0, SPIN_OP, queue, 9) == ORES_VM_C_OK);
    std::atomic<int> left{0}, ends{0};
    std::vector<std::thread> takers;
    for (int i = 0; i < 4; ++i)
        takers.emplace_back([&] {
            OresVmCTurnEnd end;
            while (ores_vm_c_queue_take(queue, &end, 1) == 1) {
                CHECK(end.token == 9);
                ++ends;
                ores_vm_c_turn_end_free(&end);
            }
            ++left;
        });
    wait_a_moment();
    ores_vm_c_queue_close(queue);
    CHECK(tenant.start(0, SPIN_OP, queue, 10) == ORES_VM_C_HOST_CLOSED);
    wait_a_moment();
    CHECK(left == 0 && ends == 0);
    tenant.kill();
    for (auto& taker : takers) taker.join();
    CHECK(ends == 1);
    ores_vm_c_queue_free(queue);
}

void a_queue_can_go_before_its_turns(OresVmCHost* host) {
    Tenant tenant(host, "orphan", KIND_FAULT, 1);
    OresVmCQueue* queue = ores_vm_c_queue_new();
    CHECK(tenant.start(0, SPIN_OP, queue, 1) == ORES_VM_C_OK && tenant.start(0, SPIN_OP, queue, 2) == ORES_VM_C_OK);
    wait_a_moment();
    ores_vm_c_queue_free(queue);
    tenant.kill();
}

// Whatever a kill does to a turn that is just being started, an accepted one gets one end and a refused one none.
void starts_race_with_kills(OresVmCHost* host) {
    for (int round = 0; round < 100; ++round) {
        Tenant tenant(host, "racing", KIND_COUNTER, 4);
        OresVmCQueue* queue = ores_vm_c_queue_new();
        std::atomic<std::uint64_t> accepted{0};
        std::vector<std::thread> starters;
        for (int actor = 0; actor < 4; ++actor)
            starters.emplace_back([&, actor] {
                for (int turn = 0; turn < 50; ++turn)
                    if (tenant.start(actor, 1, queue, 0) == ORES_VM_C_OK) ++accepted;
            });
        std::this_thread::sleep_for(std::chrono::microseconds(round * 3));
        tenant.kill();
        for (auto& starter : starters) starter.join();
        ores_vm_c_queue_close(queue);
        std::uint64_t ended = 0;
        OresVmCTurnEnd ends[16];
        while (const std::uint32_t count = ores_vm_c_queue_take(queue, ends, 16)) {
            for (std::uint32_t i = 0; i < count; ++i) ores_vm_c_turn_end_free(&ends[i]);
            ended += count;
        }
        CHECK(ended == accepted);
        ores_vm_c_queue_free(queue);
    }
}

void freeing_the_host_ends_its_turns() {
    OresVmCHost* host = ores_vm_c_host_new(1, 4);
    OresVmCQueue* queue = ores_vm_c_queue_new();
    {
        Tenant tenant(host, "last", KIND_FAULT, 1);
        CHECK(tenant.start(0, SPIN_OP, queue, 1) == ORES_VM_C_OK);
    }
    ores_vm_c_host_free(host);
    OresVmCTurnEnd end = take_one(queue);
    CHECK(end.token == 1 && end.status == ORES_VM_C_TENANT_FAILED);
    ores_vm_c_turn_end_free(&end);
    ores_vm_c_queue_free(queue);
}
} // namespace

int main() {
    CHECK(ores_vm_c_api_version() >= 2);
    OresVmCHost* host = ores_vm_c_host_new(4, 64);
    CHECK(host);
#define RUN(test) (std::puts("[ RUN  ] " #test), std::fflush(stdout), test(host))
    RUN(one_thread_for_many_turns);
    RUN(a_killed_turn_ends_once);
    RUN(bad_arguments_are_refused);
    RUN(a_closed_queue_drains);
    RUN(a_queue_can_go_before_its_turns);
    RUN(starts_race_with_kills);
    ores_vm_c_host_free(host);
    std::puts("[ RUN  ] freeing_the_host_ends_its_turns");
    freeing_the_host_ends_its_turns();
    std::puts("ASYNC_CALLS_PASS");
}
