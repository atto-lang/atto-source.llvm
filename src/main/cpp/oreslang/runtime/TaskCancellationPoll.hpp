#pragma once

#include <atomic>
#include <mutex>

namespace oreslang::runtime::detail {

// Only a false observation is speculative. Writers publish true once, while
// holding the same mutex, before committing the cancellation batch. A false
// load can linearize before that commit; true must wait for the full batch.
// This is an observation, not an admission or lifetime authority.
template <typename Mutex>
bool poll_task_cancelled(const std::atomic<bool>& flag, Mutex& graph) {
    if constexpr (std::atomic<bool>::is_always_lock_free) {
        if (!flag.load(std::memory_order_seq_cst)) return false;
    }
    std::lock_guard<Mutex> guard(graph);
    return flag.load(std::memory_order_seq_cst);
}

} // namespace oreslang::runtime::detail
