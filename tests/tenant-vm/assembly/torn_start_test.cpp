// Kills turns at any point of a start step, and checks that no actor ever shows half of one. v8/torn.atto is the program.
// Argument: the folder that lower-assembly wrote for it.
#include "oreslang/runtime/TenantVmCApi.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {
[[noreturn]] void bad(const std::string& why) {
    std::fprintf(stderr, "FAIL: %s\n", why.c_str());
    std::exit(1);
}
OresVmCGuest* load(const std::string& folder) {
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
// What a start step with that many rounds writes down.
std::int64_t work(std::int64_t rounds) {
    std::int64_t x = 1;
    for (std::int64_t i = 0; i < rounds; ++i) x = (x * 31 + 7) % 1000003;
    return x;
}

constexpr std::uint32_t DEADLINE_MS = 1;
constexpr int TENANTS = 400, THREADS = 8, TURNS = 12;
std::atomic<int> good{0}, killed{0}, ended{0};

// With `wrong` the actor is told to expect another result, and has to say so, or this test could not fail.
void run(OresVmCHost* host, OresVmCGuest* guest, int number, bool wrong) {
    std::int32_t status = 0;
    OresVmCVm* vm = ores_vm_c_open_guest(host, ("torn." + std::to_string(number)).c_str(), guest, DEADLINE_MS, &status);
    OresVmCActor* actor = vm ? ores_vm_c_spawn(host, vm, 0, &status) : nullptr;
    if (!actor) bad("no actor");
    // From far below the deadline to far above it, on any machine.
    const std::int64_t rounds = wrong ? 1 : (std::int64_t{1000} << number % 14) + number * 977;
    // The first word of a message is how many follow. Bit 16 says that they are what an actor is started with.
    const auto call = [&](const std::vector<std::int64_t>& message) {
        std::uint8_t nothing[8];
        std::uint32_t length = 0;
        status = ores_vm_c_call(host, actor, reinterpret_cast<const std::uint8_t*>(message.data()), static_cast<std::uint32_t>(8 * message.size()),
                                nothing, sizeof nothing, &length);
        if (status == ORES_VM_C_OK && length) bad("a reply of " + std::to_string(length) + " bytes");
        killed += status == ORES_VM_C_ACTOR_RESTARTED;
    };
    const std::vector<std::int64_t> start{2 | 1 << 16, rounds, work(rounds) + wrong};
    bool started = false, fail = false; // a message that fails makes the start step run again, before the message after it
    call(start);
    for (int turn = 0; turn < TURNS && status != ORES_VM_C_ACTOR_TERMINATED; ++turn) {
        started = started || status == ORES_VM_C_OK;
        call({1, fail});
        if (status == ORES_VM_C_OK && !fail) {
            ++good;
            started = fail = true;
        } else if (status == ORES_VM_C_ACTOR_RESTARTED || status == ORES_VM_C_ACTOR_TERMINATED) {
            killed -= fail && status == ORES_VM_C_ACTOR_RESTARTED;
            fail = false;
        } else if (status == ORES_VM_C_GUEST_ERROR && !started) {
            call(start); // it was killed before it had kept its arguments
        } else {
            bad("a turn ended with " + std::string(ores_vm_c_status_name(status)));
        }
    }
    const bool over = status == ORES_VM_C_ACTOR_TERMINATED;
    ended += over;
    OresVmCUsage usage;
    if (ores_vm_c_wait_idle(host, vm, 10000) != ORES_VM_C_OK || ores_vm_c_usage(host, vm, &usage) != ORES_VM_C_OK) bad("the tenant does not come to rest");
    const bool broken = usage.live_actors > (over ? 0u : 1u);
    if (broken != wrong) bad(wrong ? "the actor does not notice a wrong result" : "half a start step, with " + std::to_string(rounds) + " rounds");
    ores_vm_c_begin_shutdown(host, vm);
    ores_vm_c_wait_closed(host, vm);
    ores_vm_c_actor_free(actor);
    ores_vm_c_vm_free(vm);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) bad("needs the folder of the guest");
    OresVmCGuest* guest = load(argv[1]);
    OresVmCHost* host = ores_vm_c_host_new(THREADS, 100);
    if (!host) bad("no host");
    std::atomic<int> next{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < THREADS; ++i)
        threads.emplace_back([&] {
            for (int number; (number = next++) < TENANTS;) run(host, guest, number, number == 0);
        });
    for (std::thread& thread : threads) thread.join();
    ores_vm_c_host_free(host);
    ores_vm_c_guest_free(guest);
    std::printf("%d good turns, %d turns killed, %d of %d actors ended\n", good.load(), killed.load(), ended.load(), TENANTS);
    if (!good || !killed || !ended) bad("the times do not surround the deadline");
}
