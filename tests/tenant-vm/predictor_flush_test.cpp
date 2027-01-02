// Whether a processor forgets what it learned about branches between two tenants.
//
// The kernel module is rarely there. So on Linux a system call filter plays its part: it lets the one request succeed, or
// fail, on a device that knows nothing of it. That tests when the host asks, and where its carriers are. If the module is
// loaded, the same is done with it. Nothing here measures what a processor remembers.
#include "guests.h"
#include "oreslang/runtime/TenantVm.hpp"
#include "oreslang/runtime/TenantVmCApi.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#if defined(__linux__)
#include <cstddef>
#include <dirent.h>
#include <fstream>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace oreslang::runtime::vm;

namespace {
#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                              \
        }                                                                               \
    } while (0)

std::unique_ptr<TenantVmHost> host_with(PredictorFlushMode mode, std::uint32_t carriers, const char* device = nullptr) {
    HostLimits limits;
    limits.carriers = carriers;
    limits.max_vms = 8;
    limits.predictor_flush = mode;
    if (device) limits.predictor_flush_device = device;
    try {
        return std::make_unique<TenantVmHost>(limits);
    } catch (const std::runtime_error&) {
        return nullptr;
    }
}

struct Tenant {
    TenantVmHost& host;
    VmHandle vm;
    VmActor actor;
    std::int64_t sum = 0;

    Tenant(TenantVmHost& its, const char* name) : host(its) {
        VmSpec spec;
        spec.tenant_id = name;
        spec.module = &ores_vm_test_module;
        spec.limits.turn_deadline_ms = 20000;
        auto opened = host.open(spec);
        CHECK(opened.status == Status::Ok);
        vm = opened.handle;
        auto spawned = host.spawn_actor(vm, KIND_COUNTER);
        CHECK(spawned.status == Status::Ok);
        actor = spawned.actor;
    }
    void turn() {
        const std::int64_t in = 7;
        std::vector<std::uint8_t> bytes(8);
        std::memcpy(bytes.data(), &in, 8);
        const auto result = host.call(actor, bytes).get();
        CHECK(result.status == Status::Ok && result.payload.size() == 8);
        std::int64_t out = 0;
        std::memcpy(&out, result.payload.data(), 8);
        CHECK(out == (sum += 7));
    }
};

void options_are_exact() {
    AttoVmCHostOptions options{};
    options.carriers = options.max_vms = 1;
    options.predictor_flush = 3;
    CHECK(!atto_vm_c_host_new(&options));
    options.predictor_flush = ATTO_VM_C_PREDICTOR_FLUSH_OFF;
    OresVmCHost* host = atto_vm_c_host_new(&options);
    CHECK(host && atto_vm_c_predictor_flush(host) == ATTO_VM_C_PREDICTORS_OFF && atto_vm_c_predictor_flushes(host) == 0);
    ores_vm_c_host_free(host);
    CHECK(atto_vm_c_predictor_flush(nullptr) == ATTO_VM_C_PREDICTORS_OFF && atto_vm_c_predictor_flushes(nullptr) == 0);

    options.predictor_flush = ATTO_VM_C_PREDICTOR_FLUSH_IF_POSSIBLE;
    host = atto_vm_c_host_new(&options);
    CHECK(host);
    const std::int32_t got = atto_vm_c_predictor_flush(host);
    CHECK(got == ATTO_VM_C_PREDICTORS_FLUSHED || got == ATTO_VM_C_PREDICTORS_UNAVAILABLE);
    ores_vm_c_host_free(host);
    options.predictor_flush = ATTO_VM_C_PREDICTOR_FLUSH_REQUIRED;
    host = atto_vm_c_host_new(&options);
    CHECK(!host == (got == ATTO_VM_C_PREDICTORS_UNAVAILABLE));
    ores_vm_c_host_free(host);
}

void without_it(const char* device) {
    auto host = host_with(PredictorFlushMode::IfPossible, 2, device);
    CHECK(host && host->predictor_flushing() == PredictorFlushing::Unavailable);
    Tenant one(*host, "one"), two(*host, "two");
    for (int i = 0; i < 3; ++i) one.turn(), two.turn();
    CHECK(host->predictor_flushes() == 0);
    CHECK(!host_with(PredictorFlushMode::Required, 2, device));
}

#if defined(__linux__)
constexpr std::uint32_t kFlush = 0xA701;

// From here on the kernel answers the flush request of every thread of this process like this. The newest answer counts.
void the_request_returns(int error) {
    sock_filter steps[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_ioctl, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, args) + 8), // the low half of the second argument
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kFlush, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | static_cast<std::uint32_t>(error)),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    const sock_fprog filter{sizeof steps / sizeof *steps, steps};
    CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
    CHECK(syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &filter) == 0);
}

std::vector<int> processors() {
    cpu_set_t allowed;
    CHECK(sched_getaffinity(0, sizeof allowed, &allowed) == 0);
    std::vector<int> out;
    for (int i = 0; i < CPU_SETSIZE; ++i)
        if (CPU_ISSET(i, &allowed)) out.push_back(i);
    return out;
}

// What the kernel says about the core of a processor. Two of one core have the same text.
std::string core_of(int processor) {
    std::ifstream file("/sys/devices/system/cpu/cpu" + std::to_string(processor) + "/topology/thread_siblings_list");
    std::string text;
    CHECK(std::getline(file, text) && !text.empty());
    return text;
}

// Threads of this process that may run on one processor only: by number, and where.
std::vector<std::pair<int, int>> pinned() {
    std::vector<std::pair<int, int>> out;
    DIR* folder = opendir("/proc/self/task");
    CHECK(folder);
    while (const dirent* entry = readdir(folder)) {
        const int id = std::atoi(entry->d_name);
        cpu_set_t its;
        if (!id || sched_getaffinity(id, sizeof its, &its) != 0 || CPU_COUNT(&its) != 1) continue;
        for (int i = 0; i < CPU_SETSIZE; ++i)
            if (CPU_ISSET(i, &its)) out.emplace_back(id, i);
    }
    closedir(folder);
    return out;
}

void with_it(const char* device) {
    {
        auto host = host_with(PredictorFlushMode::Required, 1, device);
        CHECK(host && host->predictor_flushing() == PredictorFlushing::Active);
        Tenant one(*host, "one");
        std::uint64_t before = host->predictor_flushes();
        for (int i = 0; i < 5; ++i) one.turn();
        CHECK(host->predictor_flushes() - before <= 1); // one tenant after itself needs none
        Tenant two(*host, "two");
        one.turn();
        before = host->predictor_flushes();
        for (int i = 0; i < 10; ++i) two.turn(), one.turn();
        CHECK(host->predictor_flushes() - before == 20); // each turn is another tenant's than the one before
    }
    std::set<std::string> cores;
    for (const int processor : processors()) cores.insert(core_of(processor));
    const std::size_t all = cores.size();
    std::printf("%zu processors on %zu cores\n", processors().size(), all);
    {
        auto host = host_with(PredictorFlushMode::Required, static_cast<std::uint32_t>(all), device);
        CHECK(host);
        std::set<std::string> places;
        const auto threads = pinned();
        for (const auto& [thread, place] : threads) places.insert(core_of(place));
        CHECK(places == cores && threads.size() >= all); // each carrier has a core of its own
        CHECK(!host_with(PredictorFlushMode::Required, 1, device)); // and no other host gets one of those
        auto second = host_with(PredictorFlushMode::IfPossible, 1, device);
        CHECK(second && second->predictor_flushing() == PredictorFlushing::Unavailable);
        Tenant one(*host, "one"), other(*second, "one");
        one.turn(), other.turn();
    }
    CHECK(!host_with(PredictorFlushMode::Required, static_cast<std::uint32_t>(all) + 1, device));
    CHECK(host_with(PredictorFlushMode::Required, static_cast<std::uint32_t>(all), device)); // they are free again
}

// The process has to end rather than run a tenant without what the host was told it has.
template <class Break> void the_process_ends(const char* device, const char* what, Break break_it) {
    std::fflush(nullptr);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        prctl(PR_SET_DUMPABLE, 0);
        if (!std::freopen("/dev/null", "w", stderr)) std::_Exit(3);
        auto host = host_with(PredictorFlushMode::Required, 1, device);
        if (!host) std::_Exit(4);
        Tenant one(*host, "one"), two(*host, "two");
        one.turn(), two.turn();
        break_it();
        one.turn();
        std::_Exit(5);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) std::fprintf(stderr, "%s: the process ended with %#x\n", what, status);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}
#endif
} // namespace

int main() {
    CHECK(ores_vm_c_api_version() >= 11);
    options_are_exact();
    without_it("/dev/there-is-no-such-device");
    without_it("/dev/null"); // a device, but another one
#if defined(__linux__)
    if (access("/dev/atto_predictor_flush", R_OK | W_OK) == 0) {
        with_it("/dev/atto_predictor_flush");
        auto host = host_with(PredictorFlushMode::Required, 1);
        Tenant one(*host, "one"), two(*host, "two");
        const auto time = [&](Tenant& first, Tenant& second) {
            const auto began = std::chrono::steady_clock::now();
            for (int i = 0; i < 5000; ++i) first.turn(), second.turn();
            return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count() / 10000;
        };
        time(one, two);
        const double same = time(one, one), others = time(one, two);
        std::printf("the kernel module works here: %.2f us for a turn of the same tenant, %.2f us for one of another\n", same, others);
    } else {
        std::puts("the kernel module NOT_EXECUTED: it is not loaded, or this user may not use it");
    }
    the_request_returns(0);
    with_it("/dev/null");
    the_process_ends("/dev/null", "a flush that fails", [] { the_request_returns(EIO); });
    if (processors().size() > 1)
        the_process_ends("/dev/null", "a carrier that is moved", [] {
            for (const auto& [thread, place] : pinned()) {
                cpu_set_t other;
                CPU_ZERO(&other);
                for (const int processor : processors())
                    if (processor != place) CPU_SET(processor, &other);
                CHECK(sched_setaffinity(thread, sizeof other, &other) == 0);
            }
        });
#endif
    std::puts("PREDICTOR_FLUSH_PASS");
}
