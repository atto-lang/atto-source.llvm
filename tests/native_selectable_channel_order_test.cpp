#include "oreslang/runtime/NativeSelectableI64Channel.hpp"
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
using Channel = oreslang::runtime::NativeSelectableI64Channel<1, 4>;

static void writers_after_slot_reuse() {
    Channel c;
    assert(c.try_write(0));
    std::array<int, 4> seen{};
    unsigned n = 0;
    auto discarded = c.subscribe_writable([](const Channel::Subscription&) {});
    auto older = c.subscribe_writable([&](const Channel::Subscription&) { seen.at(n++) = 1; });
    auto middle = c.subscribe_writable([&](const Channel::Subscription&) { seen.at(n++) = 2; });
    assert(discarded.close());
    auto newer = c.subscribe_writable([&](const Channel::Subscription&) { seen.at(n++) = 3; });
    assert(c.try_read() == 0);
    assert((n == 3 && seen == std::array<int, 4>{1, 2, 3, 0}));
    assert(older.close() && middle.close() && newer.close());
}

static void readers_after_slot_reuse() {
    Channel c;
    std::array<int, 4> seen{};
    unsigned n = 0;
    auto discarded = c.subscribe_readable([](const Channel::Subscription&) {});
    auto older = c.subscribe_readable([&](const Channel::Subscription&) { seen.at(n++) = 1; });
    assert(discarded.close());
    auto newer = c.subscribe_readable([&](const Channel::Subscription&) { seen.at(n++) = 2; });
    assert(c.try_write(42));
    assert((n == 2 && seen == std::array<int, 4>{1, 2, 0, 0}));
    assert(older.close() && newer.close());
    assert(c.try_read() == 42);
}

static void oldest_ready_writer_commits_first() {
    Channel c;
    assert(c.try_write(0));
    auto discarded = c.subscribe_writable([](const Channel::Subscription&) {});
    auto bind = [&](std::int64_t value) {
        return c.subscribe_writable([&, value](const Channel::Subscription& token) {
            Channel::WriteStatus result;
            Channel::NotificationBatch batch;
            if (c.try_commit_write(token, value, result, batch)) {
                assert(result == Channel::WriteStatus::Written);
                batch.dispatch();
            }
        });
    };
    auto older = bind(11);
    assert(discarded.close());
    auto newer = bind(22);
    assert(c.try_read() == 0);
    assert(!older.active() && newer.active());
    assert(c.try_read() == 11);
    assert(!newer.active());
    assert(c.try_read() == 22);
    assert(!c.try_read());
}

static void terminal_notifications_follow_age() {
    Channel c;
    std::array<int, 4> seen{};
    unsigned n = 0;
    auto discarded = c.subscribe_readable([](const Channel::Subscription&) {});
    auto older = c.subscribe_readable([&](const Channel::Subscription&) { seen.at(n++) = 1; });
    assert(discarded.close());
    auto newer = c.subscribe_readable([&](const Channel::Subscription&) { seen.at(n++) = 2; });
    assert(c.close());
    assert((n == 2 && seen == std::array<int, 4>{1, 2, 0, 0}));
    assert(!older.active() && !newer.active());
}

int main() {
    writers_after_slot_reuse();
    readers_after_slot_reuse();
    oldest_ready_writer_commits_first();
    terminal_notifications_follow_age();
    std::puts("NATIVE_WAITER_AGE_ORDER_PASS scenarios=4");
}
