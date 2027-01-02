#include "oreslang/runtime/NativeHttpControlDoorbell.hpp"
#include <atomic>
#include <cassert>
#include <future>
#include <iostream>
#include <thread>

using oreslang::runtime::NativeHttpControlDoorbell;

int main() {
    NativeHttpControlDoorbell signal;
    std::atomic<unsigned> events{0};
    std::promise<void> queued, coalesced, consuming, successor;
    auto queued_future = queued.get_future();
    auto coalesced_future = coalesced.get_future();
    auto consuming_future = consuming.get_future();
    auto successor_future = successor.get_future();

    // Publish work before signaling. A concurrent close notification before
    // claim belongs to the pending turn. A close/wake arriving after claim
    // must queue the next turn, even while the current turn still runs.
    std::thread producer([&] {
        events.fetch_or(1, std::memory_order_release);
        assert(signal.try_queue());
        queued.set_value();
        coalesced_future.wait();
        consuming_future.wait();
        events.fetch_or(4, std::memory_order_release);
        assert(signal.try_queue());
        events.fetch_or(8, std::memory_order_release);
        assert(!signal.try_queue());
        successor.set_value();
    });
    std::thread close([&] {
        queued_future.wait();
        events.fetch_or(2, std::memory_order_release);
        assert(!signal.try_queue());
        coalesced.set_value();
    });
    close.join();
    assert(signal.begin_turn());
    assert(events.exchange(0, std::memory_order_acq_rel) == 3);
    consuming.set_value();
    successor_future.wait();
    assert(signal.begin_turn());
    assert(events.exchange(0, std::memory_order_acq_rel) == 12);
    assert(!signal.begin_turn());
    producer.join();
    assert(signal.coalesced() == 2);
    std::cout << "NATIVE_HTTP_ROOT_CONTROL_DOORBELL_PASS\n";
}
