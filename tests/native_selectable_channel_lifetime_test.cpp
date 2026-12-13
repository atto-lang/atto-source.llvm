#include "oreslang/runtime/NativeSelectableI64Channel.hpp"

#include <cassert>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <utility>

using Channel = oreslang::runtime::NativeSelectableI64Channel<1, 4>;

// State must not own itself through an undispatched waiter. Subscription is
// intentionally weak and must become inactive when the channel is destroyed.
static void outstanding_waiter_does_not_keep_channel_alive() {
    Channel::Subscription reader, writer;
    std::weak_ptr<int> reader_capture, writer_capture;
    {
        Channel channel;
        auto a = std::make_shared<int>(7);
        auto b = std::make_shared<int>(9);
        reader_capture = a;
        writer_capture = b;
        reader = channel.subscribe_readable([a](const Channel::Subscription&) {});
        writer = channel.subscribe_writable([b](const Channel::Subscription&) {});
        assert(reader.active() && writer.active());
    }
    assert(reader_capture.expired() && writer_capture.expired());
    assert(!reader.active() && !writer.active());
    assert(!reader.close() && !writer.close());
}

// A detached batch intentionally keeps State alive until dispatch. Moving
// transfers that lease and all callbacks exactly once, including on assignment.
static void moved_batch_transfers_notification_ownership() {
    Channel channel;
    int called = 0;
    auto reader = channel.subscribe_readable(
        [&](const Channel::Subscription&) { ++called; });
    auto writer = channel.subscribe_writable([](const Channel::Subscription&) {});
    Channel::NotificationBatch original;
    Channel::WriteStatus status;
    assert(channel.try_commit_write(writer, 42, status, original));
    assert(status == Channel::WriteStatus::Written && original.size() == 1);
    Channel::NotificationBatch next(std::move(original));
    assert(original.empty() && next.size() == 1);
    Channel::NotificationBatch final;
    final = std::move(next);
    assert(next.empty() && final.size() == 1);
    auto* same = &final;
    final = std::move(*same);
    assert(final.size() == 1);
    original.dispatch();
    next.dispatch();
    assert(called == 0);
    final.dispatch();
    final.dispatch();
    assert(called == 1 && final.empty());
    assert(reader.close());
    assert(channel.try_read() == 42);
}

static void detached_batch_retains_state_only_until_dispatch() {
    Channel::NotificationBatch batch;
    Channel::Subscription reader;
    std::weak_ptr<int> capture;
    int called = 0;
    {
        Channel channel;
        auto owner = std::make_shared<int>(42);
        capture = owner;
        reader = channel.subscribe_readable(
            [owner, &called](const Channel::Subscription& token) {
                assert(*owner == 42 && token.active());
                ++called;
            });
        auto writer = channel.subscribe_writable([](const Channel::Subscription&) {});
        Channel::WriteStatus status;
        assert(channel.try_commit_write(writer, 42, status, batch));
        assert(status == Channel::WriteStatus::Written);
    }
    assert(reader.active() && !capture.expired());
    batch.dispatch();
    assert(called == 1 && !reader.active() && capture.expired());
}

static void detached_batch_records_failure_and_releases_state() {
    Channel::NotificationBatch batch;
    Channel::Subscription reader;
    std::weak_ptr<int> capture;
    {
        Channel channel;
        auto owner = std::make_shared<int>(42);
        capture = owner;
        reader = channel.subscribe_readable(
            [owner](const Channel::Subscription&) {
                throw std::runtime_error("test notification");
            });
        auto writer = channel.subscribe_writable([](const Channel::Subscription&) {});
        Channel::WriteStatus status;
        assert(channel.try_commit_write(writer, 42, status, batch));
    }
    batch.dispatch();
    assert(batch.empty() && !reader.active() && capture.expired());
}

int main() {
    outstanding_waiter_does_not_keep_channel_alive();
    moved_batch_transfers_notification_ownership();
    detached_batch_retains_state_only_until_dispatch();
    detached_batch_records_failure_and_releases_state();
}
