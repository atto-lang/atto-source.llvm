#pragma once

#include <cstddef>
#include <stdexcept>
#include <vector>

namespace oreslang {

// Shared compiler-side inventory check. This allocates only in the compiler,
// never in the emitted guest. The parser's actor-action list is the emitter's
// execution order; ownership analysis must not silently sort an inconsistent
// list into an apparently valid one.
template <typename Function>
inline void validate_actor_send_order(const Function& fn) {
    std::vector<bool> seen(fn.actor_sends.size(), false);
    bool have_previous = false;
    std::size_t previous = 0;
    for (const auto& action : fn.actor_actions) {
        if (action.kind != decltype(action.kind)::Send)
            continue;
        if (action.index >= fn.actor_sends.size() || seen[action.index])
            throw std::runtime_error("ownership violation: invalid actor send inventory");
        const auto& send = fn.actor_sends[action.index];
        if (!send.payload)
            throw std::runtime_error("ownership violation: missing actor send payload");
        const auto offset = send.offset;
        if (have_previous && offset <= previous)
            throw std::runtime_error("ownership violation: inconsistent actor send source order");
        seen[action.index] = true;
        previous = offset;
        have_previous = true;
    }
    for (const bool present : seen)
        if (!present)
            throw std::runtime_error("ownership violation: missing actor send action");
}

} // namespace oreslang
