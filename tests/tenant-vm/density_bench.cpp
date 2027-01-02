// What a tenant costs: memory while it is idle, the time to start and to end one, and the time of a message. Not a test of
// limits: the numbers depend on the machine, so this only prints them. The guest is echo.atto, an actor without state.
//
//   tenant_vm_density_bench GUESTS_FOLDER TENANTS CARRIERS SECONDS
//
// With 0 tenants it opens as many as the system allows.
#include "oreslang/runtime/TenantVmCApi.h"
#include "typed_host.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iterator>
#include <utility>

#ifdef __APPLE__
#include <mach/mach.h>
#else
#include <unistd.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
double seconds_since(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }
void print(const char* name, double value, const char* unit) {
    std::printf("%-46s %12.2f %s\n", name, value, unit);
    std::fflush(stdout);
}

struct Memory {
    double resident = 0, page_tables = 0, mappings = 0; // the last two only on Linux
};
Memory memory() {
    Memory m;
#ifdef __APPLE__
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    CHECK(task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS);
    m.resident = static_cast<double>(info.phys_footprint);
#else
    std::ifstream status("/proc/self/status"), maps("/proc/self/maps");
    for (std::string line; std::getline(status, line);) {
        if (line.rfind("RssAnon:", 0) == 0) m.resident = 1024 * std::atof(line.c_str() + 8);
        if (line.rfind("VmPTE:", 0) == 0) m.page_tables = 1024 * std::atof(line.c_str() + 6);
    }
    m.mappings = static_cast<double>(std::count(std::istreambuf_iterator<char>(maps), {}, '\n'));
#endif
    return m;
}

struct Tenant {
    OresVmCVm* vm;
    OresVmCActor* actor;
};

struct Bench : TypedHost {
    std::vector<Tenant> tenants;
    Bytes small, large;
    Bytes reply = Bytes(1 << 17);

    Bench(const std::string& folder, std::uint32_t carriers) : TypedHost(folder) {
        ores_vm_c_host_free(host);
        host = ores_vm_c_host_new(carriers, 1'000'000);
        CHECK(host);
        small = message("");
        large = message(std::string(1000, 'x'));
    }
    Bytes message(const std::string& text) {
        return frame(0, nullptr, R"({"number": 1, "flag": true, "text": ")" + text + R"(", "colour": "Red", "shape": "Dot", "point": {"x": 1, "y": 2},
            "maybe": "None", "nested": "None", "outcome": {"Ok": 1}, "numbers": [], "texts": []})");
    }
    void call(OresVmCActor* actor, const Bytes& input) {
        std::uint32_t length = 0;
        CHECK(ores_vm_c_call(host, actor, input.data(), static_cast<std::uint32_t>(input.size()), reply.data(),
                             static_cast<std::uint32_t>(reply.size()), &length) == ORES_VM_C_OK);
    }
    // False if the system has no room for another.
    bool open() {
        std::int32_t status = -1;
        OresVmCVm* vm = ores_vm_c_open_guest(host, ("t" + std::to_string(tenants.size())).c_str(), guest, 1000, &status);
        if (!vm) {
            std::printf("%-46s %12s %s\n", "the next tenant was refused", "", ores_vm_c_status_name(status));
            return false;
        }
        OresVmCActor* actor = ores_vm_c_spawn(host, vm, 0, &status);
        CHECK(actor);
        call(actor, small);
        tenants.push_back({vm, actor});
        return true;
    }
    void close(const Tenant& tenant) {
        ores_vm_c_kill(host, tenant.vm);
        CHECK(ores_vm_c_wait_closed(host, tenant.vm) == ORES_VM_C_REASON_HOST_KILL);
        ores_vm_c_actor_free(tenant.actor);
        ores_vm_c_vm_free(tenant.vm);
    }

    // One thread that waits for each answer.
    void latency(const char* name, std::size_t among, const Bytes& input, double seconds) {
        std::vector<double> times;
        const auto start = Clock::now();
        for (std::size_t i = 0; seconds_since(start) < seconds; ++i) {
            const auto before = Clock::now();
            call(tenants[i % among].actor, input);
            times.push_back(seconds_since(before) * 1e6);
        }
        std::sort(times.begin(), times.end());
        print((std::string(name) + ", median").c_str(), times[times.size() / 2], "us");
        print((std::string(name) + ", 99 of 100 within").c_str(), times[times.size() * 99 / 100], "us");
    }
    // Always 32 messages under way, in turn to each of the first `among` tenants.
    void throughput(const char* name, std::size_t among, double seconds) {
        OresVmCQueue* queue = ores_vm_c_queue_new();
        CHECK(queue);
        std::size_t next = 0, ended = 0, open = 0;
        const auto send = [&] {
            const Tenant& to = tenants[next++ % among];
            CHECK(ores_vm_c_start(host, to.actor, small.data(), static_cast<std::uint32_t>(small.size()), queue, 0) == ORES_VM_C_OK);
            ++open;
        };
        for (int i = 0; i < 32; ++i) send();
        const auto start = Clock::now();
        bool more = true;
        while (open != 0) {
            OresVmCTurnEnd ends[64];
            const std::uint32_t count = ores_vm_c_queue_take(queue, ends, 64);
            for (std::uint32_t i = 0; i < count; ++i) {
                CHECK(ends[i].status == ORES_VM_C_OK);
                ores_vm_c_turn_end_free(&ends[i]);
            }
            open -= count;
            if (!more) continue;
            ended += count;
            if (seconds_since(start) >= seconds) {
                print(name, static_cast<double>(ended) / seconds_since(start), "messages/s");
                more = false;
                continue;
            }
            for (std::uint32_t i = 0; i < count; ++i) send();
        }
        ores_vm_c_queue_free(queue);
    }
};

} // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        std::fprintf(stderr, "usage: GUESTS_FOLDER TENANTS CARRIERS SECONDS\n");
        return 2;
    }
    const std::size_t wanted = std::strtoul(argv[2], nullptr, 10);
    const double seconds = std::atof(argv[4]);
    Bench bench(std::string(argv[1]) + "/atto_typed_echo", static_cast<std::uint32_t>(std::atoi(argv[3])));
    CHECK(bench.open()); // the first one pays for what all share

    const Memory before = memory();
    const auto start = Clock::now();
    while ((wanted == 0 || bench.tenants.size() <= wanted) && bench.open()) {}
    const double count = static_cast<double>(bench.tenants.size() - 1), opened = seconds_since(start);
    CHECK(count > 0);
    const Memory after = memory();
    print("tenants", count, "");
    print("open one, start its actor, first answer", opened / count * 1e6, "us");
    print("memory of an idle tenant", (after.resident - before.resident) / count / 1024, "KiB");
#ifndef __APPLE__
    print("page tables of an idle tenant", (after.page_tables - before.page_tables) / count / 1024, "KiB");
    print("mappings of a tenant", (after.mappings - before.mappings) / count, "");
#endif
    bench.latency("one tenant, call", 1, bench.small, seconds);
    bench.latency("one tenant, call with 1000 letters", 1, bench.large, seconds);
    bench.latency("each call to another tenant", bench.tenants.size(), bench.small, seconds);
    bench.throughput("one tenant", 1, seconds);
    bench.throughput("each message to another tenant", bench.tenants.size(), seconds);

    const auto closing = Clock::now();
    for (const Tenant& tenant : bench.tenants) bench.close(tenant);
    print("kill one and wait until it is gone", seconds_since(closing) / (count + 1) * 1e6, "us");
    bench.tenants.clear();

    // What is left is memory that the allocator keeps, or a leak. Only a leak grows with every round.
    for (int round = 1; round <= 5; ++round) {
        print(("memory left after round " + std::to_string(round)).c_str(), (memory().resident - before.resident) / 1024, "KiB");
        while (static_cast<double>(bench.tenants.size()) < count && bench.open()) {}
        for (const Tenant& tenant : bench.tenants) bench.close(tenant);
        bench.tenants.clear();
    }
    return 0;
}
