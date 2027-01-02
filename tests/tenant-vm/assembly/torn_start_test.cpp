// Kills turns at any point of a start step, and checks that no actor ever shows half of one. v8/torn.atto is the program.
// Argument: the folder that lower-assembly wrote for it.
#include "torn.hpp"

namespace {
// What a start step with that many rounds writes down.
std::int64_t work(std::int64_t rounds) {
    std::int64_t x = 1;
    for (std::int64_t i = 0; i < rounds; ++i) x = (x * 31 + 7) % 1000003;
    return x;
}

void run(OresVmCHost* host, OresVmCGuest* guest, int number) {
    const bool wrong = number == 0;
    Tenant tenant(host, guest, number);
    // From far below the deadline to far above it, on any machine.
    const std::int64_t rounds = wrong ? 1 : (std::int64_t{1000} << number % 14) + number * 977;
    const std::vector<std::int64_t> start{2 | 1 << 16, rounds, work(rounds) + wrong};
    bool started = false, fail = false; // a message that fails makes the start step run again, before the message after it
    const auto call = [&](const std::vector<std::int64_t>& message) {
        tenant.call(message);
        killed += tenant.restarted() && !fail;
    };
    call(start);
    for (int turn = 0; turn < TURNS && !tenant.over(); ++turn) {
        started = started || tenant.ok();
        call({1, fail});
        if (tenant.ok() && !fail) {
            ++good;
            started = fail = true;
        } else if (tenant.restarted() || tenant.over()) {
            fail = false;
        } else if (tenant.status == ORES_VM_C_GUEST_ERROR && !started) {
            call(start); // it was killed before it had kept its arguments
        } else {
            bad("a turn ended with " + std::string(ores_vm_c_status_name(tenant.status)));
        }
    }
    tenant.finish(wrong, "half a start step, with " + std::to_string(rounds) + " rounds");
}
} // namespace

int main(int argc, char** argv) { return run_all(argc, argv, run); }
