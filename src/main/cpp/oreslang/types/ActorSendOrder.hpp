#pragma once

#include <cstddef>
#include <stdexcept>

namespace oreslang {

// Shared compiler-side inventory check; constant auxiliary storage.
// The parser appends sends and actions together in lexical order. Require
// this exact correspondence at both the ownership checker and emitter.
template <typename Function>
inline void validate_actor_send_order(const Function& fn) {
    std::size_t expected = 0;
    std::size_t previous = 0;
    for (const auto& action : fn.actor_actions) {
        if (action.kind != decltype(action.kind)::Send)
            continue;
        if (expected >= fn.actor_sends.size() || action.index != expected)
            throw std::runtime_error("ownership violation: invalid actor send inventory");
        const auto& send = fn.actor_sends[action.index];
        if (!send.payload)
            throw std::runtime_error("ownership violation: missing actor send payload");
        const auto offset = send.offset;
        if (expected != 0 && offset <= previous)
            throw std::runtime_error("ownership violation: inconsistent actor send source order");
        previous = offset;
        ++expected;
    }
    if (expected != fn.actor_sends.size())
        throw std::runtime_error("ownership violation: missing actor send action");
}

} // namespace oreslang
