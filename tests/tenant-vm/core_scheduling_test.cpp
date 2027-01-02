// What runs beside a guest on the other hardware thread of its core, asked for through the C API.
//
// On a machine where the kernel can do it, two tenants spin on the two threads of one core, and must never run at the same
// time. Elsewhere this checks that the host says so, and that it does not start if it was told to insist.
#include "guests.h"
#include "oreslang/runtime/TenantVmCApi.h"
#include "oreslang/runtime/TenantVmCoreScheduling.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>
#if defined(__linux__)
#include <cstddef>
#include <dirent.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/syscall.h>
#include <time.h>
#endif

using oreslang::runtime::vm::CoreScheduling;

namespace {
#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                              \
        }                                                                               \
    } while (0)

OresVmCHost* host_with(std::uint32_t mode, std::uint32_t carriers = 2) {
    AttoVmCHostOptions options{};
    options.carriers = carriers;
    options.max_vms = 8;
    options.core_scheduling = mode;
    return atto_vm_c_host_new(&options);
}

void a_tenant_runs(OresVmCHost* host) {
    std::int32_t status = -1;
    OresVmCVm* vm = ores_vm_c_open(host, "one", &ores_vm_test_module, 20000, &status);
    OresVmCActor* actor = ores_vm_c_spawn(host, vm, KIND_COUNTER, &status);
    CHECK(actor);
    std::int64_t in = 7, out = 0;
    std::uint32_t length = 0;
    for (int i = 1; i <= 3; ++i) {
        CHECK(ores_vm_c_call(host, actor, reinterpret_cast<std::uint8_t*>(&in), 8, reinterpret_cast<std::uint8_t*>(&out), 8, &length) == ORES_VM_C_OK);
        CHECK(out == 7 * i);
    }
    ores_vm_c_actor_free(actor);
    ores_vm_c_vm_free(vm);
}

void options_are_exact() {
    AttoVmCHostOptions options{};
    CHECK(!atto_vm_c_host_new(nullptr) && !atto_vm_c_host_new(&options)); // no carriers
    options.carriers = options.max_vms = 1;
    options.core_scheduling = 3;
    CHECK(!atto_vm_c_host_new(&options));
    options.core_scheduling = 0;
    for (std::uint32_t& reserved : options.reserved) {
        reserved = 1;
        CHECK(!atto_vm_c_host_new(&options));
        reserved = 0;
    }
    OresVmCHost* host = atto_vm_c_host_new(&options);
    CHECK(host && atto_vm_c_core_scheduling(host) == ATTO_VM_C_BESIDE_OFF);
    a_tenant_runs(host);
    ores_vm_c_host_free(host);
    host = ores_vm_c_host_new(1, 1);
    CHECK(atto_vm_c_core_scheduling(host) == ATTO_VM_C_BESIDE_OFF && atto_vm_c_core_scheduling(nullptr) == ATTO_VM_C_BESIDE_OFF);
    ores_vm_c_host_free(host);
}

#if defined(__linux__)
std::set<int> threads() {
    std::set<int> out;
    DIR* folder = opendir("/proc/self/task");
    CHECK(folder);
    while (const dirent* entry = readdir(folder))
        if (const int id = std::atoi(entry->d_name)) out.insert(id);
    closedir(folder);
    return out;
}
unsigned long long cookie(int thread) {
    using namespace oreslang::runtime::vm::internal;
    unsigned long long out = 0;
    CHECK(prctl(kPrSchedCore, kSchedCoreGet, static_cast<unsigned long>(thread), kScopeThread, &out) == 0);
    return out;
}

// Two processors that are threads of one core and that this process may use, or none.
std::vector<int> siblings() {
    cpu_set_t allowed;
    CHECK(sched_getaffinity(0, sizeof allowed, &allowed) == 0);
    std::vector<std::pair<std::string, int>> seen;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed)) continue;
        std::FILE* file = std::fopen(("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/topology/thread_siblings_list").c_str(), "r");
        if (!file) continue;
        char list[256] = "";
        const bool read = std::fgets(list, sizeof list, file) != nullptr;
        std::fclose(file);
        if (!read) continue;
        for (const auto& [core, other] : seen)
            if (core == list) return {other, cpu};
        seen.emplace_back(list, cpu);
    }
    return {};
}

double cpu_seconds(int thread) {
    timespec time{};
    CHECK(clock_gettime(static_cast<clockid_t>((~static_cast<unsigned>(thread) << 3) | 6), &time) == 0); // as in linux/posix-timers.h
    return static_cast<double>(time.tv_sec) + static_cast<double>(time.tv_nsec) / 1e9;
}

// CPU time that two tenants got together, in parts of the time that passed, when both spin on one core.
double both_spin_on_one_core(std::uint32_t mode, const std::vector<int>& cpus) {
    const std::set<int> before = threads();
    OresVmCHost* host = host_with(mode);
    CHECK(host);
    std::vector<OresVmCVm*> vms;
    std::vector<OresVmCActor*> actors;
    std::int32_t status = -1;
    for (const char* name : {"left", "right"}) {
        vms.push_back(ores_vm_c_open(host, name, &ores_vm_test_module, 2000, &status));
        actors.push_back(ores_vm_c_spawn(host, vms.back(), KIND_RESTARTABLE, &status));
        CHECK(actors.back());
    }
    OresVmCQueue* queue = ores_vm_c_queue_new();
    std::int64_t spin = RESTART_SPIN;
    for (auto* actor : actors) CHECK(ores_vm_c_start(host, actor, reinterpret_cast<std::uint8_t*>(&spin), 8, queue, 0) == ORES_VM_C_OK);
    // The host starts its carriers first, and then its watchdog.
    std::vector<int> carriers;
    for (const int thread : threads())
        if (!before.count(thread)) carriers.push_back(thread);
    CHECK(carriers.size() >= 2);
    for (std::size_t i = 0; i < 2; ++i) {
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(cpus[i], &one);
        CHECK(sched_setaffinity(carriers[i], sizeof one, &one) == 0);
    }
    const auto used_so_far = [&] { return cpu_seconds(carriers[0]) + cpu_seconds(carriers[1]); };
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // until both are where they should be
    const auto began = std::chrono::steady_clock::now();
    const double used_before = used_so_far();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const double used = (used_so_far() - used_before) / std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    OresVmCTurnEnd end;
    for (int i = 0; i < 2; ++i) {
        CHECK(ores_vm_c_queue_take(queue, &end, 1) == 1 && end.status == ORES_VM_C_ACTOR_RESTARTED);
        ores_vm_c_turn_end_free(&end);
    }
    for (std::size_t i = 0; i < 2; ++i) {
        ores_vm_c_actor_free(actors[i]);
        ores_vm_c_vm_free(vms[i]);
    }
    ores_vm_c_queue_free(queue);
    ores_vm_c_host_free(host);
    return used;
}

void every_carrier_is_alone() {
    const std::set<int> before = threads();
    OresVmCHost* host = host_with(ATTO_VM_C_CORE_SCHEDULING_REQUIRED, 4);
    CHECK(host);
    std::set<unsigned long long> cookies;
    int plain = 0;
    for (const int thread : threads()) {
        if (before.count(thread)) continue; // a thread of an earlier host can still be listed for a moment after it ended
        const unsigned long long its = cookie(thread);
        if (its == 0) ++plain;
        else cookies.insert(its);
    }
    CHECK(cookie(0) == 0); // this thread, which belongs to the embedding program, stays as it was
    CHECK(cookies.size() == 4 && plain == 1); // the other one is the watchdog, which runs no guest
    a_tenant_runs(host);
    ores_vm_c_host_free(host);
}

// From here on the system refuses core scheduling to this thread and to those that it starts, as an old kernel or a container can.
void take_core_scheduling_away() {
    sock_filter steps[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_prctl, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, args)), // the low half, as both processors are little-endian
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, oreslang::runtime::vm::internal::kPrSchedCore, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    const sock_fprog filter{sizeof steps / sizeof *steps, steps};
    CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
    CHECK(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &filter) == 0);
}

void a_refusal_is_noticed(std::int32_t before) {
    take_core_scheduling_away();
    const std::int32_t want = before == ATTO_VM_C_BESIDE_NOT_NEEDED ? before : ATTO_VM_C_BESIDE_UNAVAILABLE;
    OresVmCHost* host = host_with(ATTO_VM_C_CORE_SCHEDULING_IF_POSSIBLE);
    CHECK(host && atto_vm_c_core_scheduling(host) == want);
    a_tenant_runs(host);
    ores_vm_c_host_free(host);
    host = host_with(ATTO_VM_C_CORE_SCHEDULING_REQUIRED);
    CHECK(!host == (want == ATTO_VM_C_BESIDE_UNAVAILABLE));
    ores_vm_c_host_free(host);
    std::printf("when the system refuses: %s\n", want == ATTO_VM_C_BESIDE_UNAVAILABLE ? "no host if it is required" : "still not needed");
}
#endif
} // namespace

int main() {
    CHECK(ores_vm_c_api_version() >= 10);
    options_are_exact();
    OresVmCHost* host = host_with(ATTO_VM_C_CORE_SCHEDULING_IF_POSSIBLE);
    CHECK(host);
    const std::int32_t got = atto_vm_c_core_scheduling(host);
    a_tenant_runs(host);
    ores_vm_c_host_free(host);
    const char* const names[] = {"", "nothing runs beside a guest", "no core has two hardware threads", "the system cannot prevent it"};
    CHECK(got >= 1 && got <= 3);
    std::printf("beside a guest: %s\n", names[got]);
    // In a thread of its own, because the answer changes the thread that asks.
    CoreScheduling expected{};
    std::thread([&] { expected = oreslang::runtime::vm::internal::schedule_this_thread_alone(); }).join();
    CHECK(static_cast<std::int32_t>(expected) == got);

    host = host_with(ATTO_VM_C_CORE_SCHEDULING_REQUIRED);
    CHECK(!host == (got == ATTO_VM_C_BESIDE_UNAVAILABLE));
    CHECK(atto_vm_c_core_scheduling(host) == (host ? got : ATTO_VM_C_BESIDE_OFF));
    ores_vm_c_host_free(host);
#if defined(__linux__)
    if (got == ATTO_VM_C_BESIDE_NOTHING) {
        every_carrier_is_alone();
        const std::vector<int> cpus = siblings();
        if (cpus.empty()) {
            std::puts("two tenants on one core NOT_EXECUTED: this process may not use both threads of any core");
#if !defined(TENANT_VM_INTERRUPTS_DEFERRED) // nothing could end the spinning
        } else {
            double off = 0, on = 0;
            for (int attempt = 0; attempt < 5 && off < 1.4; ++attempt) off = both_spin_on_one_core(ATTO_VM_C_CORE_SCHEDULING_OFF, cpus);
            on = both_spin_on_one_core(ATTO_VM_C_CORE_SCHEDULING_REQUIRED, cpus);
            std::printf("two spinning tenants on processors %d and %d got %.2f of the time without, and %.2f with it\n", cpus[0], cpus[1], off, on);
            CHECK(off >= 1.4); // or the measurement shows nothing
            CHECK(on <= 1.15);
#endif
        }
    }
#endif
#if defined(__linux__)
    a_refusal_is_noticed(got);
#endif
    std::puts("CORE_SCHEDULING_PASS");
}
