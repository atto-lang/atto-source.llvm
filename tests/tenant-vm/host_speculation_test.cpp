// Host calls with numbers a guest made up, built three ways:
//   as shipped          every one is refused
//   MISPREDICT          every check is skipped, as on a CPU that predicted it wrongly: must stay in bounds
//   and NO_CLAMP        the same without the clamps: must crash, or this test could not notice one missing
#include "oreslang/runtime/TenantVm.hpp"

#include <cstdio>
#include <cstring>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <sys/wait.h>
#include <unistd.h>

using namespace oreslang::runtime::vm;

namespace {
enum Op : std::int64_t { SEND, STOP, SPAWN, FREE, REPLY };
struct Request { std::int64_t op; std::uint64_t number; };

std::int64_t guest(const OresVmHostApi* host, void*, std::uint8_t* cage, std::uint64_t, std::uint32_t,
                   std::uint32_t input, std::uint32_t, std::uint32_t output, std::uint32_t) {
    const Request r = *ORES_VM_AT(Request, cage, input);
    std::uint64_t result = 0;
    switch (r.op) {
        case SEND: result = static_cast<std::uint64_t>(host->send(r.number, input, 8)); break;
        case STOP: result = static_cast<std::uint64_t>(host->stop(r.number)); break;
        case SPAWN: result = host->spawn(static_cast<std::uint32_t>(r.number)); break;
        case FREE: result = static_cast<std::uint64_t>(host->free(static_cast<std::uint32_t>(r.number), 16, 16)); break;
        default: return static_cast<std::int64_t>(r.number);
    }
    *ORES_VM_AT(std::uint64_t, cage, output) = result;
    return 8;
}
const OresVmGuestKind kinds[] = {{guest, 16, 8192, 256, 0, 0, 0}};
const OresVmGuestModule module = {ORES_VM_GUEST_ABI_VERSION, 1, kinds};

TurnResult ask(Op op, std::uint64_t number) {
    TenantVmHost host;
    VmSpec spec;
    spec.tenant_id = "t";
    spec.module = &module;
    auto vm = host.open(spec);
    auto actor = host.spawn_actor(vm.handle, 0);
    const Request r{op, number};
    std::vector<std::uint8_t> payload(sizeof r);
    std::memcpy(payload.data(), &r, sizeof r);
    return host.call(actor.actor, payload).get();
}

struct Case { const char* name; Op op; std::uint64_t number; };
const Case cases[] = {
    {"send", SEND, 0x7fffffff},
    {"stop", STOP, 0x7fffffff},
    {"spawn", SPAWN, 0x7fffffff},
    {"free", FREE, 16}, // below the actor's heap, so its page number wraps to a huge one
    {"reply", REPLY, std::uint64_t{5} << 30},
};
} // namespace

int main() {
    int failures = 0;
    for (const Case& c : cases) {
        std::fflush(stdout);
        const pid_t child = fork(); // the test may crash; guests never run in a child otherwise
        if (child == 0) {
#if defined(__linux__)
            prctl(PR_SET_DUMPABLE, 0); // a crash dump of the reserved address space takes up to a minute
#endif
            const TurnResult r = ask(c.op, c.number);
            std::uint64_t value = 0;
            if (r.payload.size() == 8) std::memcpy(&value, r.payload.data(), 8);
#if defined(ORES_VM_TEST_MISPREDICT)
            // Acted on slot, kind or page 0 instead, or returned nothing. Being here at all is the result.
            _exit(r.status == Status::Ok ? 0 : 1);
#else
            _exit(c.op == REPLY ? r.status != Status::ReplyTooLarge : r.status != Status::Ok || value != 0);
#endif
        }
        int status = 0;
        waitpid(child, &status, 0);
#if defined(ORES_VM_TEST_NO_CLAMP)
        const bool ok = !(WIFEXITED(status) && WEXITSTATUS(status) == 0);
#else
        const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
        std::printf("  %-6s %s (%s %d)\n", c.name, ok ? "ok" : "FAILED", WIFSIGNALED(status) ? "signal" : "exit",
                    WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
        failures += !ok;
    }
    return failures != 0;
}
