// Each limit of one tenant, and what it used, through the C API. A neighbour with the default limits must not notice.
#include "guests.h"
#include "oreslang/runtime/TenantVmCApi.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#if defined(TENANT_VM_INTERRUPTS_DEFERRED) // nothing could end a spin that makes no calls
#define SPIN RESTART_SPIN_IN_HOST_CALLS
#else
#define SPIN RESTART_SPIN
#endif

namespace {
#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                              \
        }                                                                               \
    } while (0)

OresVmCLimits defaults() {
    OresVmCLimits limits;
    std::memset(&limits, 0xff, sizeof limits);
    ores_vm_c_default_limits(&limits);
    limits.turn_deadline_ms = 20000; // the machine may be busy
    return limits;
}

struct Tenant {
    OresVmCHost* host;
    OresVmCVm* vm;
    std::vector<OresVmCActor*> actors;
    Tenant(OresVmCHost* h, const OresVmCLimits& limits, const char* name = "limited") : host(h) {
        std::int32_t status = -1;
        vm = ores_vm_c_open_limited(h, name, &ores_vm_test_module, &limits, &status);
        CHECK(vm && status == ORES_VM_C_OK);
    }
    Tenant(OresVmCHost* h, OresVmCVm* v) : host(h), vm(v) {}
    ~Tenant() {
        ores_vm_c_kill(host, vm);
        ores_vm_c_wait_closed(host, vm);
        for (auto* actor : actors) ores_vm_c_actor_free(actor);
        ores_vm_c_vm_free(vm);
    }
    std::int32_t spawn(std::uint32_t kind) {
        std::int32_t status = -1;
        OresVmCActor* actor = ores_vm_c_spawn(host, vm, kind, &status);
        CHECK(!actor == (status != ORES_VM_C_OK));
        if (actor) actors.push_back(actor);
        return status;
    }
    std::int32_t call(std::vector<std::int64_t> input, std::int64_t* reply = nullptr, std::size_t actor = 0) {
        std::int64_t out = 0;
        std::uint32_t length = 0;
        const std::int32_t status =
            ores_vm_c_call(host, actors[actor], reinterpret_cast<const std::uint8_t*>(input.data()),
                           static_cast<std::uint32_t>(input.size() * 8), reinterpret_cast<std::uint8_t*>(&out), 8, &length);
        if (reply) *reply = out;
        return status;
    }
    std::int32_t start(std::vector<std::int64_t> input, OresVmCQueue* queue, std::size_t actor = 0) {
        return ores_vm_c_start(host, actors[actor], reinterpret_cast<const std::uint8_t*>(input.data()),
                               static_cast<std::uint32_t>(input.size() * 8), queue, 0);
    }
    OresVmCUsage usage() const {
        OresVmCUsage out;
        std::memset(&out, 0xff, sizeof out);
        CHECK(ores_vm_c_usage(host, vm, &out) == ORES_VM_C_OK);
        return out;
    }
    void wait_for_turns(std::uint64_t turns) const {
        while (usage().turns < turns) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
};

// A queue that is freed with whatever is in it.
struct Ends {
    OresVmCQueue* queue = ores_vm_c_queue_new();
    ~Ends() { ores_vm_c_queue_free(queue); }
};

void defaults_and_bad_limits(OresVmCHost* host) {
    OresVmCLimits plain;
    std::memset(&plain, 0xff, sizeof plain);
    ores_vm_c_default_limits(&plain);
    CHECK(plain.heap_bytes == 64u << 20 && plain.max_queued_bytes == 16u << 20 && plain.cpu_budget_ms == 0);
    CHECK(plain.max_actors == 4096 && plain.mailbox_capacity == 64 && plain.max_inflight == 65536);
    CHECK(plain.max_parallel_turns == 4 && plain.max_payload_bytes == 65536 && plain.max_reply_bytes == 65536);
    CHECK(plain.turn_deadline_ms == 1000 && plain.restart_budget == 3 && plain.restart_window_ms == 10000 &&
          plain.restart_backoff_ms == 10);
    ores_vm_c_default_limits(nullptr);

    std::int32_t status = -1;
    const auto refused = [&](const OresVmCLimits* limits) {
        status = -1;
        return !ores_vm_c_open_limited(host, "bad", &ores_vm_test_module, limits, &status) &&
               status == ORES_VM_C_INVALID_ARGUMENT;
    };
    CHECK(refused(nullptr));
#define ZERO_IS_REFUSED(name) do { OresVmCLimits l = defaults(); l.name = 0; CHECK(refused(&l)); } while (0)
    ZERO_IS_REFUSED(heap_bytes);
    ZERO_IS_REFUSED(max_actors);
    ZERO_IS_REFUSED(mailbox_capacity);
    ZERO_IS_REFUSED(max_inflight);
    ZERO_IS_REFUSED(max_parallel_turns);
    ZERO_IS_REFUSED(max_payload_bytes);
    ZERO_IS_REFUSED(max_reply_bytes);
    ZERO_IS_REFUSED(turn_deadline_ms);
    ZERO_IS_REFUSED(restart_window_ms);
    OresVmCLimits huge = defaults();
    huge.heap_bytes = std::uint64_t{1} << 32; // more than a guest can address
    CHECK(refused(&huge));
    OresVmCVm* none = ores_vm_c_open_guest_limited(host, "bad", nullptr, &plain, &status);
    CHECK(!none && status == ORES_VM_C_INVALID_ARGUMENT);
}

void memory(OresVmCHost* host) {
    OresVmCLimits limits = defaults();
    limits.heap_bytes = 3u << 20;
    Tenant tenant(host, limits);
    CHECK(tenant.spawn(KIND_LARGE) == ORES_VM_C_OK); // a little over 1 MiB each
    CHECK(tenant.spawn(KIND_LARGE) == ORES_VM_C_OK);
    CHECK(tenant.spawn(KIND_LARGE) == ORES_VM_C_HEAP_BUDGET);
    const OresVmCUsage usage = tenant.usage();
    CHECK(usage.live_actors == 2 && usage.used_bytes >= 2u << 20 && usage.used_bytes <= usage.committed_bytes);
    CHECK(usage.committed_bytes <= limits.heap_bytes + (64u << 10)); // plus the page at 0, which nobody can use
}

void actors(OresVmCHost* host) {
    OresVmCLimits limits = defaults();
    limits.max_actors = 2;
    Tenant tenant(host, limits);
    CHECK(tenant.spawn(KIND_COUNTER) == ORES_VM_C_OK && tenant.spawn(KIND_COUNTER) == ORES_VM_C_OK);
    CHECK(tenant.spawn(KIND_COUNTER) == ORES_VM_C_ACTOR_QUOTA);
}

void waiting_mail(OresVmCHost* host) {
    for (const int what : {0, 1, 2}) {
        OresVmCLimits limits = defaults();
        if (what == 0) limits.mailbox_capacity = 2;
        if (what == 1) limits.max_inflight = 2;
        // The core adds the cost of its own record to each message, so this has room for one, and not for very many.
        if (what == 2) limits.max_queued_bytes = 600;
        Tenant tenant(host, limits);
        CHECK(tenant.spawn(KIND_RESTARTABLE) == ORES_VM_C_OK);
        Ends ends;
        CHECK(tenant.start({RESTART_SPIN_IN_HOST_CALLS, 0}, ends.queue) == ORES_VM_C_OK);
        tenant.wait_for_turns(1); // it runs, so it no longer waits
        std::uint64_t accepted = 0;
        std::int32_t status;
        while ((status = tenant.start({RESTART_ADD, 1}, ends.queue)) == ORES_VM_C_OK) CHECK(++accepted < 60);
        CHECK(status == (what == 0 ? ORES_VM_C_MAILBOX_FULL : ORES_VM_C_BUSY));
        CHECK(what == 2 ? accepted >= 1 : accepted == 2);
        CHECK(tenant.usage().waiting_messages == accepted);
    }
}

void message_sizes(OresVmCHost* host) {
    OresVmCLimits limits = defaults();
    limits.max_payload_bytes = 8;
    limits.max_reply_bytes = 7;
    Tenant tenant(host, limits);
    CHECK(tenant.spawn(KIND_TINY_SCRATCH) == ORES_VM_C_OK && tenant.spawn(KIND_HOSTILE) == ORES_VM_C_OK);
    CHECK(tenant.call({1, 2}, nullptr, 1) == ORES_VM_C_PAYLOAD_TOO_LARGE);
    Tenant counter(host, limits, "counter");
    CHECK(counter.spawn(KIND_COUNTER) == ORES_VM_C_OK);
    CHECK(counter.call({5}) == ORES_VM_C_REPLY_TOO_LARGE); // it replies with 8 bytes
}

void one_turn(OresVmCHost* host) {
    OresVmCLimits limits = defaults();
    limits.turn_deadline_ms = 30;
    Tenant tenant(host, limits);
    CHECK(tenant.spawn(KIND_RESTARTABLE) == ORES_VM_C_OK);
    CHECK(tenant.call({SPIN, 0}) == ORES_VM_C_ACTOR_RESTARTED);
    std::int64_t total = 0;
    CHECK(tenant.call({RESTART_ADD, 4}, &total) == ORES_VM_C_OK && total == 4);
    const OresVmCUsage usage = tenant.usage();
    CHECK(usage.turns == 2 && usage.actor_restarts == 1 && usage.turn_ns >= 30000000 && usage.live_actors == 1);
}

void total_turn_time(OresVmCHost* host) {
    OresVmCLimits limits = defaults();
    limits.cpu_budget_ms = 20;
    Tenant tenant(host, limits);
    CHECK(tenant.spawn(KIND_BURN) == ORES_VM_C_OK);
    std::uint64_t calls = 0;
    std::int32_t status;
    while ((status = tenant.call({1000000})) == ORES_VM_C_OK) CHECK(++calls < 10000);
    CHECK(status == ORES_VM_C_TENANT_FAILED || status == ORES_VM_C_NOT_RUNNING || status == ORES_VM_C_STALE_HANDLE);
    CHECK(ores_vm_c_wait_closed(host, tenant.vm) == ORES_VM_C_REASON_CPU_BUDGET);
    CHECK(tenant.usage().turn_ns >= 20000000);
}

// Two turns that each wait for the other: with one thread they never meet.
void threads_at_once(OresVmCHost* host) {
    for (const std::uint32_t threads : {2u, 1u}) {
        OresVmCLimits limits = defaults();
        limits.max_parallel_turns = threads;
        Tenant tenant(host, limits);
        CHECK(tenant.spawn(KIND_CONCURRENT) == ORES_VM_C_OK);
        Ends ends;
        CHECK(tenant.start({CONC_MEET, 2, 7}, ends.queue) == ORES_VM_C_OK);
        CHECK(tenant.start({CONC_MEET, 2, 7}, ends.queue) == ORES_VM_C_OK);
        if (threads == 1) {
            tenant.wait_for_turns(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            CHECK(tenant.usage().turns == 1 && tenant.usage().waiting_messages == 1);
            continue;
        }
        for (int i = 0; i < 2; ++i) {
            OresVmCTurnEnd end{};
            CHECK(ores_vm_c_queue_take(ends.queue, &end, 1) == 1 && end.status == ORES_VM_C_OK);
            ores_vm_c_turn_end_free(&end);
        }
    }
}

void restarts(OresVmCHost* host) {
    for (const std::uint32_t budget : {0u, 2u}) {
        OresVmCLimits limits = defaults();
        limits.restart_budget = budget;
        limits.restart_window_ms = 600000;
        limits.restart_backoff_ms = 0;
        Tenant tenant(host, limits);
        CHECK(tenant.spawn(KIND_RESTARTABLE) == ORES_VM_C_OK);
        for (std::uint32_t i = 0; i < budget; ++i)
            CHECK(tenant.call({RESTART_ADD_THEN_TRAP, 1}) == ORES_VM_C_ACTOR_RESTARTED);
        CHECK(tenant.call({RESTART_ADD_THEN_TRAP, 1}) == ORES_VM_C_ACTOR_TERMINATED);
        const OresVmCUsage usage = tenant.usage();
        CHECK(usage.actor_restarts == budget && usage.actors_terminated == 1 && usage.live_actors == 0);
        CHECK(usage.turns == budget + 1);
    }
}

void restart_times(OresVmCHost* host) {
    OresVmCLimits limits = defaults();
    limits.restart_budget = 1;
    limits.restart_window_ms = 1;
    limits.restart_backoff_ms = 0;
    Tenant forgetful(host, limits);
    CHECK(forgetful.spawn(KIND_RESTARTABLE) == ORES_VM_C_OK);
    for (int i = 0; i < 3; ++i) { // each failure is out of the window before the next
        CHECK(forgetful.call({RESTART_ADD_THEN_TRAP, 1}) == ORES_VM_C_ACTOR_RESTARTED);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    limits.restart_backoff_ms = 200;
    Tenant slow(host, limits, "slow");
    CHECK(slow.spawn(KIND_RESTARTABLE) == ORES_VM_C_OK);
    CHECK(slow.call({RESTART_ADD_THEN_TRAP, 1}) == ORES_VM_C_ACTOR_RESTARTED);
    const auto failed = std::chrono::steady_clock::now();
    CHECK(slow.call({RESTART_ADD, 1}) == ORES_VM_C_OK);
    CHECK(std::chrono::steady_clock::now() - failed >= std::chrono::milliseconds(150));
}

void stack_of_one_turn(OresVmCHost* host) {
    AttoVmCOpenOptions options;
    std::memset(&options, 0xff, sizeof options);
    atto_vm_c_default_open_options(&options);
    atto_vm_c_default_open_options(nullptr);
    CHECK(options.actor_stack_bytes == 0 && options.limits.max_actors == 4096 && options.limits.turn_deadline_ms == 1000);
    for (const std::uint32_t value : options.reserved) CHECK(value == 0);
    options.limits = defaults();

    std::int64_t frames[2];
    for (const int limited : {0, 1}) {
        options.actor_stack_bytes = limited ? 512u << 10 : 0;
        std::int32_t status = -1;
        OresVmCVm* vm = atto_vm_c_open_with(host, "deep", &ores_vm_test_module, &options, &status);
        CHECK(vm && status == ORES_VM_C_OK);
        Tenant tenant(host, vm);
        CHECK(tenant.spawn(KIND_RESTARTABLE) == ORES_VM_C_OK);
        CHECK(tenant.call({RESTART_COUNT_FRAMES, 1024}) == ORES_VM_C_ACTOR_RESTARTED);
        CHECK(tenant.call({RESTART_ADD, 0}, &frames[limited]) == ORES_VM_C_OK);
    }
    CHECK(frames[1] > 400 && frames[1] <= 512 && frames[0] > 5000);

    const auto refused = [&](const AttoVmCOpenOptions* o) {
        std::int32_t status = -1;
        if (atto_vm_c_open_with(host, "bad", &ores_vm_test_module, o, &status) || status != ORES_VM_C_INVALID_ARGUMENT) return false;
        status = -1;
        return !atto_vm_c_open_guest_with(host, "bad", nullptr, o, &status) && status == ORES_VM_C_INVALID_ARGUMENT &&
               !atto_vm_c_deploy_open_with(nullptr, "bad", "bad", o, nullptr);
    };
    CHECK(refused(nullptr));
    options.actor_stack_bytes = 1000;
    CHECK(refused(&options));
    options.actor_stack_bytes = 8u << 20;
    CHECK(refused(&options));
    options.actor_stack_bytes = 0;
    options.reserved[6] = 1;
    CHECK(refused(&options));
}

// What a bill is made from: the numbers stay after the tenant is gone, and no turn is missing.
void usage_after_the_end(OresVmCHost* host) {
    Tenant tenant(host, defaults());
    OresVmCUsage usage = tenant.usage();
    CHECK(usage.turns == 0 && usage.turn_ns == 0 && usage.live_actors == 0 && usage.waiting_messages == 0);
    CHECK(tenant.spawn(KIND_BURN) == ORES_VM_C_OK);
    Ends ends;
    for (int i = 0; i < 40; ++i) CHECK(tenant.start({100000}, ends.queue) == ORES_VM_C_OK);
    CHECK(ores_vm_c_begin_shutdown(host, tenant.vm) == ORES_VM_C_OK);
    std::uint64_t before = 0;
    do { // while it ends, the numbers only grow
        usage = tenant.usage();
        CHECK(usage.turns >= before);
        before = usage.turns;
    } while (usage.live_actors != 0);
    CHECK(ores_vm_c_wait_closed(host, tenant.vm) == ORES_VM_C_REASON_NONE);
    usage = tenant.usage();
    CHECK(usage.turns == 40 && usage.turn_ns > 0);
    CHECK(usage.committed_bytes == 0 && usage.used_bytes == 0 && usage.live_actors == 0 && usage.waiting_messages == 0);

    OresVmCUsage ignored;
    CHECK(ores_vm_c_usage(nullptr, tenant.vm, &ignored) == ORES_VM_C_INVALID_ARGUMENT);
    CHECK(ores_vm_c_usage(host, nullptr, &ignored) == ORES_VM_C_INVALID_ARGUMENT);
    CHECK(ores_vm_c_usage(host, tenant.vm, nullptr) == ORES_VM_C_INVALID_ARGUMENT);
    OresVmCHost* other = ores_vm_c_host_new(1, 1);
    CHECK(ores_vm_c_usage(other, tenant.vm, &ignored) == ORES_VM_C_FOREIGN_HANDLE);
    ores_vm_c_host_free(other);
}
} // namespace

int main() {
    CHECK(ores_vm_c_api_version() == 12);
    OresVmCHost* host = ores_vm_c_host_new(4, 64);
    CHECK(host);
    {
        Tenant neighbour(host, defaults(), "neighbour");
        CHECK(neighbour.spawn(KIND_COUNTER) == ORES_VM_C_OK);
        std::int64_t calls = 0;
#define RUN(test)                                                                    \
    do {                                                                             \
        std::puts("[ RUN  ] " #test);                                                \
        std::fflush(stdout);                                                         \
        test(host);                                                                  \
        std::int64_t total = 0;                                                      \
        CHECK(neighbour.call({1}, &total) == ORES_VM_C_OK && total == ++calls);      \
    } while (0)
        RUN(defaults_and_bad_limits);
        RUN(memory);
        RUN(actors);
        RUN(waiting_mail);
        RUN(message_sizes);
        RUN(one_turn);
        RUN(total_turn_time);
        RUN(threads_at_once);
        RUN(restarts);
        RUN(restart_times);
        RUN(stack_of_one_turn);
        RUN(usage_after_the_end);
        const OresVmCUsage usage = neighbour.usage();
        CHECK(usage.turns == static_cast<std::uint64_t>(calls) && usage.actor_restarts == 0);
    }
    ores_vm_c_host_free(host);
    std::puts("LIMITS_PASS");
}
