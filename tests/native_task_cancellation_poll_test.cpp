#include "TaskCancellationPoll.hpp"

#include <atomic>
#include <cassert>
#include <future>
#include <mutex>
#include <thread>

using oreslang::runtime::detail::poll_task_cancelled;

struct CountingMutex {
    unsigned locks = 0;
    void lock() { ++locks; }
    void unlock() {}
};

int main() {
    CountingMutex counted;
    std::atomic<bool> bit{false};
    assert(!poll_task_cancelled(bit, counted));
    assert(counted.locks == (std::atomic<bool>::is_always_lock_free ? 0u : 1u));
    bit.store(true);
    const auto prior = counted.locks;
    assert(poll_task_cancelled(bit, counted));
    assert(counted.locks == prior + 1);

    // Two children staged under the graph lock. A false read may occur
    // before commit. A true read must not escape while the writer holds it.
    for (unsigned i = 0; i < 1000; ++i) {
        std::mutex graph;
        std::atomic<bool> first{false}, second{false};
        std::atomic<bool> committed{false};
        std::promise<void> entered;
        std::future<void> ready = entered.get_future();
        std::unique_lock<std::mutex> writer(graph);
        first.store(true);
        std::thread reader([&] {
            entered.set_value();
            assert(poll_task_cancelled(first, graph));
            assert(committed.load());
            assert(poll_task_cancelled(second, graph));
        });
        ready.wait();
        if constexpr (std::atomic<bool>::is_always_lock_free)
            assert(!poll_task_cancelled(second, graph));
        second.store(true);
        committed.store(true);
        writer.unlock();
        reader.join();
        assert(poll_task_cancelled(first, graph));
        assert(poll_task_cancelled(second, graph));
    }
}
