// Kills turns at any point while they write a large state, and checks that no actor ever keeps a part of it. v9/ledger.atto is
// the program. Argument: the folder that lower-assembly wrote for it.
#include "torn.hpp"

namespace {
constexpr std::int64_t STEP = 1000000;

void run(OresVmCHost* host, OresVmCGuest* guest, int number) {
    const bool wrong = number == 0;
    Tenant tenant(host, guest, number);
    // How often a turn writes the whole state: from far below the deadline to far above it, on any machine.
    const std::int64_t times = wrong ? 1 : (std::int64_t{1} << number % 13) + number % 7;
    std::int64_t least = 0; // what the last turn that ended well has written
    for (int turn = 1; turn <= TURNS && !tenant.over(); ++turn) {
        tenant.call({3, 0, turn * STEP, times});
        if (tenant.ok()) {
            ++good;
            least = turn * STEP + times;
        } else if (tenant.restarted()) {
            ++killed;
        } else if (!tenant.over()) {
            bad("a turn ended with " + std::string(ores_vm_c_status_name(tenant.status)));
        }
        if (tenant.over()) break;
        tenant.call({3, 1, least + wrong, times});
        if (!tenant.ok() && !tenant.restarted() && !tenant.over()) bad("a check ended with " + std::string(ores_vm_c_status_name(tenant.status)));
    }
    tenant.finish(wrong, "a part of a state, written " + std::to_string(times) + " times in a turn");
}
} // namespace

int main(int argc, char** argv) { return run_all(argc, argv, run); }
