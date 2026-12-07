// Bounded explicit-state model for the owner-runtime lifecycle.
// This verifies the abstract transition contract only; it is not a proof of
// C++ implementation refinement or an unbounded liveness proof.
#include <cstdint>
#include <iostream>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>

namespace {
enum class Phase : std::uint8_t { Active, Retiring, Retired };
enum class Defect : std::uint8_t {
    None, FinishWithDirectLease, UnregisterWithDirectLease, ExitWithRegistryLease
};
struct State {
    Phase phase{Phase::Active};
    bool executing{false};
    bool owner_open{true};
    bool registry_lease{false};
    bool direct_lease{false};
    bool unregistered{false};
};
using Key = std::uint32_t;
Key key(const State& s) {
    return static_cast<Key>(s.phase)
        | (static_cast<Key>(s.executing) << 2)
        | (static_cast<Key>(s.owner_open) << 3)
        | (static_cast<Key>(s.registry_lease) << 4)
        | (static_cast<Key>(s.direct_lease) << 5)
        | (static_cast<Key>(s.unregistered) << 6);
}
bool invariant(const State& s, std::string& why) {
    if (s.registry_lease && !s.executing) {
        why = "registry lease outlived its acquiring execution scope";
        return false;
    }
    if (s.unregistered && s.direct_lease) {
        why = "owner unregistered while an untracked direct lease existed";
        return false;
    }
    if (s.phase == Phase::Retired &&
        (s.executing || s.owner_open || s.registry_lease || s.direct_lease)) {
        why = "domain retired before owner/lease/execution quiescence";
        return false;
    }
    if (!s.owner_open && !s.unregistered && s.phase != Phase::Retired) {
        why = "owner closed without unregister or completed retirement";
        return false;
    }
    return true;
}
template<class F>
void add(std::set<Key>& seen, std::queue<State>& work, State s, F&& valid) {
    if (!valid(s)) return;
    if (seen.insert(key(s)).second) work.push(s);
}
struct Result { bool safe; std::size_t states; std::size_t edges; std::string failure; };
Result explore(Defect defect) {
    State initial;
    std::queue<State> work;
    std::set<Key> seen;
    work.push(initial);
    seen.insert(key(initial));
    std::size_t edges = 0;
    while (!work.empty()) {
        const State s = work.front();
        work.pop();
        std::string why;
        if (!invariant(s, why)) return {false, seen.size(), edges, why};
        auto push = [&](State n) {
            ++edges;
            std::string local;
            if (!invariant(n, local)) {
                throw std::runtime_error(local);
            }
            if (seen.insert(key(n)).second) work.push(n);
        };
        if (s.phase == Phase::Active && !s.executing) {
            auto n=s; n.executing=true; push(n); // enter execution scope
        }
        if (s.executing &&
            (!s.registry_lease || defect == Defect::ExitWithRegistryLease)) {
            auto n=s; n.executing=false; push(n); // leave scope
        }
        if (s.phase == Phase::Active) {
            auto n=s; n.phase=Phase::Retiring; push(n); // begin retirement
        }
        if (s.phase == Phase::Active && s.executing && s.owner_open &&
            !s.registry_lease) {
            auto n=s; n.registry_lease=true; push(n); // acquire ABI lease
        }
        if (s.executing && s.registry_lease) {
            auto n=s; n.registry_lease=false; push(n); // release in same scope
        }
        if (s.executing && s.owner_open && !s.direct_lease) {
            auto n=s; n.direct_lease=true; push(n); // trusted direct owner issue
        }
        if (s.direct_lease) {
            auto n=s; n.direct_lease=false; push(n); // direct RAII release
        }
        if (s.phase == Phase::Active && s.executing && s.owner_open &&
            (!s.direct_lease || defect == Defect::UnregisterWithDirectLease)) {
            auto n=s; n.owner_open=false; n.unregistered=true; push(n);
        }
        if (s.phase == Phase::Retiring && !s.executing && !s.registry_lease &&
            (!s.direct_lease || defect == Defect::FinishWithDirectLease)) {
            auto n=s; n.owner_open=false; n.phase=Phase::Retired; push(n);
        }
    }
    return {true, seen.size(), edges, {}};
}
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
}
int main() {
    try {
        const auto good = explore(Defect::None);
        require(good.safe && good.states > 1, "valid lifecycle model failed");
        const auto bad_finish = explore(Defect::FinishWithDirectLease);
        const auto bad_unregister = explore(Defect::UnregisterWithDirectLease);
        const auto bad_scope = explore(Defect::ExitWithRegistryLease);
        require(!bad_finish.safe, "model failed to detect premature retirement mutant");
        require(!bad_unregister.safe, "model failed to detect direct-lease unregister mutant");
        require(!bad_scope.safe, "model failed to detect scope-exit lease mutant");
        std::cout << "OWNER_LEASE_BOUNDED_MODEL_PASS states=" << good.states
                  << " transitions=" << good.edges
                  << " mutants_detected=3/3\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "OWNER_LEASE_BOUNDED_MODEL_FAIL: " << e.what() << "\n";
        return 1;
    }
}
