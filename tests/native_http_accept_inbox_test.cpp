#include "oreslang/runtime/NativeHttpAcceptInbox.hpp"
#include <atomic>
#include <cassert>
#include <future>
#include <iostream>
#include <thread>

using oreslang::runtime::NativeHttpAcceptInbox;

int main() {
    std::mutex publication_mutex;
    NativeHttpAcceptInbox inbox(publication_mutex);
    std::atomic<bool> waiting{false};
    std::atomic<unsigned> ready_wakes{0};
    std::promise<void> queued, consumer_ordered;
    auto queued_future = queued.get_future();
    auto ordered_future = consumer_ordered.get_future();

    // Pause the transport just after publishing data into the inbox, before
    // attempting the accept notification. An already active root's direct
    // accept must not consume the item and install a new waiter during this
    // window. No sleep or assumed relative thread speed is needed.
    auto publish_ready = [&] {
        if (waiting.exchange(false)) ++ready_wakes;
    };
    std::thread producer([&] {
        assert(inbox.push_and_publish(17, [&] {
            queued.set_value();
            ordered_future.wait();
            publish_ready();
        }));
    });
    std::thread consumer([&] {
        queued_future.wait();
        assert(inbox.has_ready());
        auto accept_then_wait = [&] {
            std::uint64_t slot = 0;
            assert(inbox.try_pop(slot) && slot == 17);
            assert(!inbox.has_ready());
            std::lock_guard<std::mutex> lock(publication_mutex);
            waiting = true;
        };
        // When the producer already owns the publication lock, let it
        // finish before attempting the pop. On the old unlocked publication
        // path, force the direct pop and the new wait before notification.
        std::unique_lock<std::mutex> probe(publication_mutex, std::try_to_lock);
        if (probe.owns_lock()) {
            probe.unlock();
            accept_then_wait();
            consumer_ordered.set_value();
        } else {
            consumer_ordered.set_value();
            accept_then_wait();
        }
    });
    producer.join();
    consumer.join();
    assert(waiting && ready_wakes == 0 && !inbox.has_ready());

    // A different, freshly admitted item may wake that actual waiter.
    assert(inbox.push_and_publish(29, publish_ready));
    assert(!waiting && ready_wakes == 1);
    std::uint64_t slot = 0;
    assert(inbox.try_pop(slot) && slot == 29 && !inbox.has_ready());
    std::cout << "NATIVE_HTTP_ACCEPT_PUBLICATION_INTERLEAVING_PASS\n";
}
