#pragma once

#include <cstddef>
#include <stdexcept>
#include <type_traits>

namespace oreslang {

// The parser appends each send to the inventory and to the action sequence.
// Require the same complete, strictly ordered sequence at each consumer.
// This checks structural correspondence only, not ownership/type authority.
template <class Function>
void validate_actor_send_inventory(const Function& function) {
    std::size_t expected = 0;
    std::size_t previous = 0;
    for (const auto& action : function.actor_actions) {
        using Kind = std::decay_t<decltype(action.kind)>;
        if (action.kind != Kind::Send) continue;
        if (expected >= function.actor_sends.size() || action.index != expected)
            throw std::runtime_error("invalid or reordered actor send inventory");
        const auto& send = function.actor_sends[expected];
        if (!send.payload || (expected != 0 && send.offset <= previous))
            throw std::runtime_error("invalid actor send payload or source order");
        previous = send.offset;
        ++expected;
    }
    if (expected != function.actor_sends.size())
        throw std::runtime_error("missing actor send inventory action");
}

} // namespace oreslang
