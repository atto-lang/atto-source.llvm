#include "oreslang/types/ActorSendOrder.hpp"
#include <algorithm>
#include <array>
#include <iostream>

static constexpr int test_payload = 42;
struct Send { std::size_t offset; const int* payload = &test_payload; };
struct Action {
    enum class Kind { Send, Stop };
    Kind kind;
    std::size_t index;
};
struct Function {
    std::vector<Send> actor_sends;
    std::vector<Action> actor_actions;
};

static bool accepted(const Function& fn) {
    try { oreslang::validate_actor_send_order(fn); return true; }
    catch (const std::runtime_error&) { return false; }
}

int main() {
    unsigned cases = 0, positives = 0;
    auto verify = [&](const std::array<unsigned, 3>& offsets) {
        std::array<unsigned, 3> expected{0, 1, 2};
        std::sort(expected.begin(), expected.end(), [&](unsigned a, unsigned b) {
            return offsets[a] < offsets[b];
        });
        const bool distinct = offsets[expected[0]] < offsets[expected[1]] &&
                              offsets[expected[1]] < offsets[expected[2]];
        unsigned combinations = 1;
        for (unsigned length = 0; length <= 5; ++length, combinations *= 5) {
            for (unsigned word = 0; word < combinations; ++word) {
                Function fn{{{offsets[0]}, {offsets[1]}, {offsets[2]}}, {}};
                std::vector<unsigned> sequence;
                unsigned rest = word;
                for (unsigned j = 0; j < length; ++j, rest /= 5) {
                    const unsigned digit = rest % 5;
                    if (digit == 4) fn.actor_actions.push_back({Action::Kind::Stop, 0});
                    else {
                        fn.actor_actions.push_back({Action::Kind::Send, digit});
                        sequence.push_back(digit);
                    }
                }
                const bool oracle = distinct && sequence.size() == expected.size() &&
                    std::equal(sequence.begin(), sequence.end(), expected.begin());
                if (accepted(fn) != oracle) throw std::runtime_error("inventory oracle mismatch");
                ++cases;
                positives += oracle;
            }
        }
    };
    std::array<unsigned, 3> offsets{10, 20, 30};
    do { verify(offsets); } while (std::next_permutation(offsets.begin(), offsets.end()));
    verify({10, 10, 30});
    if (!accepted(Function{})) throw std::runtime_error("empty inventory rejected");
    Function complete{{{10}, {20}}, {{Action::Kind::Send, 0}, {Action::Kind::Send, 1}}};
    if (!accepted(complete)) throw std::runtime_error("complete payload inventory rejected");
    for (auto& send : complete.actor_sends) {
        send.payload = nullptr;
        if (accepted(complete)) throw std::runtime_error("null payload accepted");
        send.payload = &test_payload;
    }
    std::cout << "PASS " << cases << " exhaustive inventories; " << positives
              << " accepted; " << cases - positives << " rejected; empty inventory accepted; 2 null payload cases rejected\n";
}
