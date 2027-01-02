// A process that handles faults itself, like the CLR or the JVM, starts a tenant VM host. Its fault
// handler must go on getting the signal mask it asked for, and a guest's fault must not leave that
// mask behind on the carrier.
#include "oreslang/runtime/TenantVm.hpp"

#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <pthread.h>

using namespace oreslang::runtime::vm;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %-66s %s\n", what, ok ? "ok" : "FAILED");
    failures += !ok;
}
bool blocked(int signal) {
    sigset_t mask;
    pthread_sigmask(SIG_SETMASK, nullptr, &mask);
    return sigismember(&mask, signal) == 1;
}

volatile std::sig_atomic_t faults = 0, held = 0, reentrant = 0;
sigjmp_buf recovered;
// The host process's own handler, installed before the tenant VM host exists.
void own_handler(int, siginfo_t*, void*) {
    faults = faults + 1;
    held = blocked(SIGUSR1);
    reentrant = !blocked(SIGSEGV);
    siglongjmp(recovered, 1);
}

std::int64_t guest(const OresVmHostApi*, void*, std::uint8_t* cage, std::uint64_t, std::uint32_t, std::uint32_t input,
                   std::uint32_t, std::uint32_t output, std::uint32_t) {
    if (*ORES_VM_AT(std::uint64_t, cage, input)) return *ORES_VM_AT(volatile std::int64_t, cage, 0); // unmapped
    // Not something a real guest can do. It reports the mask that the carrier runs turns with.
    *ORES_VM_AT(std::uint64_t, cage, output) = blocked(SIGUSR1) || blocked(SIGSEGV) || blocked(SIGURG);
    return 8;
}
const OresVmGuestKind kinds[] = {{guest, 16, 0, 64, 0, 0, 0}};
const OresVmGuestModule module = {ORES_VM_GUEST_ABI_VERSION, 1, kinds};

TurnResult turn(TenantVmHost& host, const char* tenant, std::uint64_t fault) {
    VmSpec spec;
    spec.tenant_id = tenant;
    spec.module = &module;
    auto vm = host.open(spec);
    auto actor = host.spawn_actor(vm.handle, 0);
    std::vector<std::uint8_t> payload(sizeof fault);
    std::memcpy(payload.data(), &fault, sizeof fault);
    TurnResult result = host.call(actor.actor, payload).get();
    host.kill(vm.handle);
    host.wait_closed(vm.handle); // frees the name for the next round
    return result;
}
} // namespace

int main() {
    struct sigaction action {};
    action.sa_sigaction = own_handler;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGUSR1);
    for (int s : {SIGSEGV, SIGBUS}) sigaction(s, &action, nullptr);

    HostLimits limits;
    limits.carriers = 1; // so the turn after a fault runs on the thread that faulted
    TenantVmHost host(limits);

    volatile std::uintptr_t unmapped = 8; // volatile, or gcc rejects the write below
    if (sigsetjmp(recovered, 1) == 0) *reinterpret_cast<volatile int*>(unmapped) = 1;
    check(faults == 1, "the process's own handler still gets the process's own fault");
    check(held, "with the signals blocked that it asked to block");
    check(reentrant, "and its own signal open, as it asked");

    for (int round = 0; round < 3; ++round) {
        check(turn(host, "faulting", 1).status == Status::TenantFailed, "a guest fault ends its tenant");
        const TurnResult after = turn(host, "after", 0);
        std::uint64_t mask = 1;
        if (after.payload.size() == 8) std::memcpy(&mask, after.payload.data(), 8);
        check(after.status == Status::Ok && mask == 0, "the next turn on that carrier has no signal blocked");
    }
    check(faults == 1, "no guest fault reached the process's handler");
    return failures != 0;
}
