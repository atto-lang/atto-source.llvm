// Hot upgrade through the C API, as a host in another language does it. upgrade_test.cpp has the cases of the core.
#include "oreslang/runtime/TenantVmCApi.h"
#include "oreslang/runtime/TenantVmGuestLoader.hpp"
#include "guests.h"
#include "upgrade_guest.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

namespace {
#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                              \
        }                                                                               \
    } while (0)

OresVmCGuest* load(const char* path) {
    std::ifstream in(path, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(in), {}};
    OresVmCGuest* guest = ores_vm_c_guest_load(path, oreslang::runtime::vm::sha256_hex(bytes.data(), bytes.size()).c_str());
    CHECK(guest);
    return guest;
}

Tally ask(OresVmCHost* host, OresVmCActor* actor, std::int64_t what, std::int64_t a = 0) {
    const std::int64_t message[] = {what, a, 0};
    Tally reply{};
    std::uint32_t length = 0;
    CHECK(ores_vm_c_call(host, actor, reinterpret_cast<const std::uint8_t*>(message), sizeof message,
                         reinterpret_cast<std::uint8_t*>(&reply), sizeof reply, &length) == ORES_VM_C_OK);
    CHECK(length == sizeof reply);
    return reply;
}

struct Result : AttoVmCUpgrade {
    Result() { std::memset(static_cast<AttoVmCUpgrade*>(this), 0xff, sizeof(AttoVmCUpgrade)); }
    bool empty() const { return !code_generation && !switched && !left && !kind && !reserved; }
};
} // namespace

int main(int argc, char** argv) {
    CHECK(argc >= 3);
    OresVmCHost* host = ores_vm_c_host_new(2, 8);
    OresVmCGuest *first = load(argv[1]), *second = load(argv[2]);
    std::int32_t status = -1;
    OresVmCLimits limits;
    ores_vm_c_default_limits(&limits);
    limits.turn_deadline_ms = 2000;
    limits.restart_backoff_ms = 0;
    // Both ways to open a library give the VM its contract.
    OresVmCVm* vms[] = {ores_vm_c_open_guest_limited(host, "one", first, &limits, &status), ores_vm_c_open_guest(host, "two", first, 20000, &status)};
    for (OresVmCVm* vm : vms) {
        CHECK(vm);
        OresVmCActor* actor = ores_vm_c_spawn(host, vm, KIND_TALLY, &status);
        OresVmCActor* program = ores_vm_c_spawn(host, vm, KIND_MAIN, &status);
        CHECK(actor && program);
        CHECK(ask(host, actor, TALLY_ADD, 5).version == 1);
        Result up;
        CHECK(atto_vm_c_upgrade(host, vm, second, 20000, &up) == ORES_VM_C_OK);
        CHECK(up.code_generation == 2 && up.switched == 1 && up.left == 1 && up.kind == 0 && up.reserved == 0);
        const Tally after = ask(host, actor, TALLY_ADD, 7);
        CHECK(after.version == 2 && after.total == 12 && after.starts == 1);
        CHECK(ask(host, program, 0).version == 1);
        CHECK(atto_vm_c_upgrade(host, vm, first, 20000, nullptr) == ORES_VM_C_OK);
        CHECK(ask(host, actor, TALLY_READ).version == 1);
        ores_vm_c_actor_free(program);
        ores_vm_c_actor_free(actor);
    }
    // The handle of a library may go while a tenant still runs its code.
    CHECK(atto_vm_c_upgrade(host, vms[0], second, 20000, nullptr) == ORES_VM_C_OK);
    ores_vm_c_guest_free(second);
    OresVmCActor* actor = ores_vm_c_spawn(host, vms[0], KIND_TALLY, &status);
    CHECK(actor && ask(host, actor, TALLY_ADD, 1).version == 2);

    // A turn that does not end in time. The tenant goes on with the code it had.
    OresVmCQueue* queue = ores_vm_c_queue_new();
    const std::int64_t spin[] = {TALLY_SPIN, 0, 0};
    OresVmCUsage usage;
    CHECK(ores_vm_c_usage(host, vms[0], &usage) == ORES_VM_C_OK);
    const std::uint64_t turns = usage.turns;
    CHECK(ores_vm_c_start(host, actor, reinterpret_cast<const std::uint8_t*>(spin), sizeof spin, queue, 1) == ORES_VM_C_OK);
    do CHECK(ores_vm_c_usage(host, vms[0], &usage) == ORES_VM_C_OK); while (usage.turns == turns);
    Result busy;
    CHECK(atto_vm_c_upgrade(host, vms[0], first, 1, &busy) == ORES_VM_C_BUSY && busy.empty());
    OresVmCTurnEnd end;
    CHECK(ores_vm_c_queue_take(queue, &end, 1) == 1 && end.status == ORES_VM_C_ACTOR_RESTARTED);
    ores_vm_c_turn_end_free(&end);
    CHECK(ask(host, actor, TALLY_READ).version == 2);

    // Refusals.
    OresVmCVm* plain = ores_vm_c_open(host, "three", &ores_vm_test_module, 20000, &status);
    CHECK(plain);
    Result none;
    CHECK(atto_vm_c_upgrade(host, plain, first, 20000, &none) == ATTO_VM_C_NO_CONTRACT && none.empty());
    CHECK(std::strcmp(ores_vm_c_status_name(ATTO_VM_C_NO_CONTRACT), "NoContract") == 0);
    CHECK(atto_vm_c_upgrade(nullptr, plain, first, 0, nullptr) == ORES_VM_C_INVALID_ARGUMENT);
    CHECK(atto_vm_c_upgrade(host, nullptr, first, 0, nullptr) == ORES_VM_C_INVALID_ARGUMENT);
    CHECK(atto_vm_c_upgrade(host, plain, nullptr, 0, nullptr) == ORES_VM_C_INVALID_ARGUMENT);
    ores_vm_c_kill(host, vms[1]);
    ores_vm_c_wait_closed(host, vms[1]);
    CHECK(atto_vm_c_upgrade(host, vms[1], first, 0, nullptr) != ORES_VM_C_OK);

    ores_vm_c_queue_free(queue);
    ores_vm_c_actor_free(actor);
    for (OresVmCVm* vm : vms) ores_vm_c_vm_free(vm);
    ores_vm_c_vm_free(plain);
    ores_vm_c_guest_free(first);
    ores_vm_c_host_free(host);
    std::puts("UPGRADE_C_API_PASS");
}
