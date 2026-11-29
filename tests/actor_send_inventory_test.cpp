#include "oreslang/types/ActorSendInventory.hpp"
#include <iostream>
#include <memory>
#include <vector>

struct Send { std::unique_ptr<int> payload; std::size_t offset; };
struct Action { enum class Kind { Send, Stop, Spawn }; Kind kind; std::size_t index; };
struct Function { std::vector<Send> actor_sends; std::vector<Action> actor_actions; };

static bool accepted(const Function& f) {
    try { oreslang::validate_actor_send_inventory(f); return true; }
    catch (const std::runtime_error&) { return false; }
}
static void require(bool ok) { if (!ok) throw std::runtime_error("inventory regression"); }

int main() {
    using Kind = Action::Kind;
    std::size_t cases = 0, good = 0;
    // All action sequences of length 0..5: two valid send indices,
    // one out-of-range index, one stop and one spawn.
    for (unsigned len = 0, count = 1; len <= 5; ++len, count *= 5) {
        for (unsigned code = 0; code < count; ++code) {
            Function f;
            f.actor_sends.push_back({std::make_unique<int>(1), 10});
            f.actor_sends.push_back({std::make_unique<int>(2), 20});
            std::vector<std::size_t> actual;
            unsigned n = code;
            for (unsigned i = 0; i < len; ++i, n /= 5) {
                const unsigned a = n % 5;
                if (a < 3) { f.actor_actions.push_back({Kind::Send, a}); actual.push_back(a); }
                else f.actor_actions.push_back({a == 3 ? Kind::Stop : Kind::Spawn, 0});
            }
            const bool expected = actual == std::vector<std::size_t>{0, 1};
            require(accepted(f) == expected);
            ++cases;
            good += expected;
        }
    }
    Function f;
    require(accepted(f));
    f.actor_actions = {{Kind::Send, 0}};
    require(!accepted(f));
    f.actor_sends.push_back({nullptr, 10});
    require(!accepted(f));
    f.actor_sends[0].payload = std::make_unique<int>(1);
    require(accepted(f));
    f.actor_sends.push_back({std::make_unique<int>(2), 10});
    f.actor_actions.push_back({Kind::Send, 1});
    require(!accepted(f));
    f.actor_sends[1].offset = 9;
    require(!accepted(f));
    std::cout << "HOST_ONLY cases=" << cases << " accepted=" << good
              << " rejected=" << cases-good << " boundary_checks=6\n";
}
