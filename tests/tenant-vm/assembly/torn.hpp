// What the two tests that kill turns share.
#pragma once
#include "oreslang/runtime/TenantVmCApi.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

[[noreturn]] inline void bad(const std::string& why) {
    std::fprintf(stderr, "FAIL: %s\n", why.c_str());
    std::exit(1);
}
inline OresVmCGuest* load(const std::string& folder) {
    std::ifstream file(folder + "/manifest.json");
    const std::string manifest(std::istreambuf_iterator<char>(file), {});
    const auto field = [&](const std::string& name) {
        const std::string before = "\"" + name + "\": \"";
        const auto at = manifest.find(before);
        if (at == std::string::npos) bad("no " + name + " in " + folder);
        return manifest.substr(at + before.size(), manifest.find('"', at + before.size()) - at - before.size());
    };
    OresVmCGuest* guest = ores_vm_c_guest_load((folder + "/" + field("library")).c_str(), field("sha256").c_str());
    if (!guest) bad("cannot load " + folder);
    return guest;
}

constexpr int TENANTS = 400, TURNS = 12;
inline std::atomic<int> good{0}, killed{0}, ended{0};

// A tenant with an actor of kind 0. A Broken is an actor that it starts when it sees what no whole turn has made.
struct Tenant {
    OresVmCHost* host;
    OresVmCVm* vm;
    OresVmCActor* actor;
    std::int32_t status = 0; // of the last call

    Tenant(OresVmCHost* on, OresVmCGuest* guest, int number) : host(on) {
        vm = ores_vm_c_open_guest(host, ("torn." + std::to_string(number)).c_str(), guest, 1, &status); // one millisecond for a turn
        actor = vm ? ores_vm_c_spawn(host, vm, 0, &status) : nullptr;
        if (!actor) bad("no actor");
    }
    ~Tenant() {
        ores_vm_c_begin_shutdown(host, vm);
        ores_vm_c_wait_closed(host, vm);
        ores_vm_c_actor_free(actor);
        ores_vm_c_vm_free(vm);
    }
    // The first word of a message is how many follow. Bit 16 says that they are what an actor is started with.
    void call(const std::vector<std::int64_t>& message) {
        std::uint8_t nothing[8];
        std::uint32_t length = 0;
        status = ores_vm_c_call(host, actor, reinterpret_cast<const std::uint8_t*>(message.data()),
                                static_cast<std::uint32_t>(8 * message.size()), nothing, sizeof nothing, &length);
        if (status == ORES_VM_C_OK && length) bad("a reply of " + std::to_string(length) + " bytes");
    }
    bool ok() const { return status == ORES_VM_C_OK; }
    bool restarted() const { return status == ORES_VM_C_ACTOR_RESTARTED; }
    bool over() const { return status == ORES_VM_C_ACTOR_TERMINATED; }
    // `wrong` is whether the actor was told to expect another result. Then it has to say so, or the test could not fail.
    void finish(bool wrong, const std::string& what) {
        ended += over();
        OresVmCUsage usage;
        if (ores_vm_c_wait_idle(host, vm, 10000) != ORES_VM_C_OK || ores_vm_c_usage(host, vm, &usage) != ORES_VM_C_OK)
            bad("the tenant does not come to rest");
        if ((usage.live_actors > (over() ? 0u : 1u)) != wrong) bad(wrong ? "the actor does not notice a wrong result" : what);
    }
};

// Runs `tenant(host, guest, number)` for each tenant.
template <class Run> int run_all(int argc, char** argv, Run tenant) {
    if (argc != 2) bad("needs the folder of the guest");
    OresVmCGuest* guest = load(argv[1]);
    OresVmCHost* host = ores_vm_c_host_new(8, 100);
    if (!host) bad("no host");
    std::atomic<int> next{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i)
        threads.emplace_back([&] {
            for (int number; (number = next++) < TENANTS;) tenant(host, guest, number);
        });
    for (std::thread& thread : threads) thread.join();
    ores_vm_c_host_free(host);
    ores_vm_c_guest_free(guest);
    std::printf("%d good turns, %d turns killed, %d of %d actors ended\n", good.load(), killed.load(), ended.load(), TENANTS);
    if (!good || !killed || !ended) bad("the times do not surround the deadline");
    return 0;
}
