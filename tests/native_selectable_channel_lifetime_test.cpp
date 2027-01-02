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

// A captured callback is advisory, not ownership of its slot. Reuse of the
// slot must never allow the old token to consume data or revoke the new waiter.
static void revoked_token_cannot_commit_or_close_reused_slot() {
    Channel channel;
    int stale_notifications = 0;
    auto old = channel.subscribe_readable([&](const Channel::Subscription& token) {
        ++stale_notifications;
        Channel::ReadResult result;
        Channel::NotificationBatch batch;
        assert(!channel.try_commit_read(token, result, batch));
        assert(!token.close() && batch.empty());
    });
    auto writer = channel.subscribe_writable([](const Channel::Subscription&) {});
    Channel::NotificationBatch pending;
    Channel::WriteStatus status;
    assert(channel.try_commit_write(writer, 42, status, pending));
    assert(status == Channel::WriteStatus::Written && pending.size() == 1);
    assert(old.close());
    auto replacement = channel.subscribe_readable([](const Channel::Subscription&) {});
    assert(replacement.active());
    pending.dispatch();
    assert(stale_notifications == 1 && replacement.active() && channel.size() == 1);
    Channel::ReadResult result;
    Channel::NotificationBatch batch;
    assert(channel.try_commit_read(replacement, result, batch));
    assert(result.status == Channel::ReadStatus::Value && result.value == 42);
    batch.dispatch();
    assert(!replacement.active() && channel.pending_readers() == 0);
}

static void advisory_terminal_retains_exact_token_until_commit() {
    Channel channel;
    int notified = 0;
    auto reader = channel.subscribe_readable_advisory([&](const Channel::Subscription& token) {
        assert(token.active());
        ++notified;
    });
    assert(channel.close());
    assert(notified == 1 && reader.active());
    Channel::ReadResult result;
    Channel::NotificationBatch batch;
    assert(channel.try_commit_read(reader, result, batch));
    assert(result.status == Channel::ReadStatus::Eof && batch.size() == 0);
    batch.dispatch();
    assert(!reader.active() && channel.pending_readers() == 0);
    assert(!channel.try_commit_read(reader, result, batch));
}

static void foreign_channel_token_cannot_consume_or_publish() {
    Channel a, b;
    auto reader = a.subscribe_readable([](const Channel::Subscription&) {});
    auto writer = a.subscribe_writable([](const Channel::Subscription&) {});
    assert(b.try_write(9));
    Channel::ReadResult read;
    Channel::WriteStatus write;
    Channel::NotificationBatch batch;
    assert(!b.try_commit_read(reader, read, batch));
    assert(!b.try_commit_write(writer, 42, write, batch));
    assert(batch.empty() && reader.active() && writer.active());
    assert(b.try_read() == 9 && a.size() == 0);
    assert(reader.close() && writer.close());
}

int main() {
    outstanding_waiter_does_not_keep_channel_alive();
    moved_batch_transfers_notification_ownership();
    detached_batch_retains_state_only_until_dispatch();
    detached_batch_records_failure_and_releases_state();
    revoked_token_cannot_commit_or_close_reused_slot();
    advisory_terminal_retains_exact_token_until_commit();
    foreign_channel_token_cannot_consume_or_publish();
}
