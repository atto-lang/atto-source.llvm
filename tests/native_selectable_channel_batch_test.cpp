#include "oreslang/runtime/NativeSelectableI64Channel.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <limits>
#include <stdexcept>
#include <thread>

using oreslang::runtime::NativeSelectableI64Channel;
constexpr auto lo = std::numeric_limits<std::int64_t>::min();
constexpr auto hi = std::numeric_limits<std::int64_t>::max();

// Independent queue oracle, every history through length four.
template <std::size_t Capacity>
static void histories(unsigned& traces, unsigned& steps) {
    using C = NativeSelectableI64Channel<Capacity, 4>;
    using W = typename C::WriteStatus;
    using R = typename C::ReadStatus;
    unsigned combinations = 1;
    for (unsigned length = 1; length <= 4; ++length) {
        combinations *= 6;
        for (unsigned code = 0; code < combinations; ++code) {
            C c;
            std::deque<std::int64_t> q;
            bool closed = false;
            unsigned events = code;
            auto send = [&](const auto& payload, W got) {
                const auto want = closed ? W::Closed :
                    payload.size() > Capacity - q.size() ? W::WouldBlock : W::Written;
                assert(got == want);
                if (want == W::Written)
                    for (auto value : payload) q.push_back(value);
            };
            for (unsigned i = 0; i < length; ++i, ++steps, events /= 6) {
                switch (events % 6) {
                case 0: {
                    const std::array<std::int64_t, 0> values{};
                    send(values, c.try_write_batch(values)); break;
                }
                case 1: send(std::array<std::int64_t, 1>{lo}, c.try_write_result(lo)); break;
                case 2: {
                    const std::array<std::int64_t, 2> values{0, hi};
                    send(values, c.try_write_batch(values)); break;
                }
                case 3: {
                    const std::array<std::int64_t, 3> values{7, -1, 8};
                    send(values, c.try_write_batch(values)); break;
                }
                case 4: {
                    auto r = c.try_read_result();
                    if (q.empty()) assert(r.status == (closed ? R::Eof : R::WouldBlock));
                    else { assert(r.status == R::Value && r.value == q.front()); q.pop_front(); }
                    break;
                }
                case 5: assert(c.close() == !closed); closed = true; break;
                }
                assert(c.size() == q.size() && c.closed() == closed);
                assert(c.pending_readers() == 0 && c.pending_writers() == 0);
            }
            c.close();
            for (auto v : q) { auto r = c.try_read_result(); assert(r.status == R::Value && r.value == v); }
            assert(c.try_read_result().status == R::Eof);
            ++traces;
        }
    }
}

using C = NativeSelectableI64Channel<3, 4>;
using W = C::WriteStatus;
struct ThrowCopy {
    bool* armed;
    explicit ThrowCopy(bool& flag) : armed(&flag) {}
    ThrowCopy(const ThrowCopy& other) : armed(other.armed) {
        if (*armed) throw std::runtime_error("copy failure");
    }
    ThrowCopy(ThrowCopy&&) noexcept = default;
    void operator()(const C::Subscription&) const {}
};

static void notification_and_failure() {
    C c;
    unsigned calls = 0;
    auto reader = c.subscribe_readable([&](const C::Subscription&) {
        ++calls;
        assert(c.size() == 2);
        throw std::runtime_error("notification failure");
    });
    assert(c.try_write_batch(std::array<std::int64_t, 0>{}) == W::Written && calls == 0);
    assert(c.try_write_batch(std::array<std::int64_t, 4>{1, 2, 3, 4}) == W::WouldBlock && calls == 0);
    assert(c.try_write_batch(std::array<std::int64_t, 2>{lo, hi}) == W::Written);
    assert(calls == 1 && c.has_notification_failure() && !reader.active());
    assert(c.try_read() == lo && c.try_read() == hi);
    bool armed = false;
    auto waiter = c.subscribe_readable(ThrowCopy(armed));
    armed = true;
    // Target copies happen only at publication, after the batch is committed.
    assert(c.try_write_batch(std::array<std::int64_t, 2>{1, 2}) == W::Written);
    assert(c.size() == 2 && c.has_notification_failure() && !waiter.active());
    armed = false;
    assert(!waiter.close());
    assert(c.try_read() == 1 && c.try_read() == 2);
    assert(c.try_write(42));
    assert(c.try_read() == 42);
}

static void close_races() {
    for (unsigned i = 0; i < 200; ++i) {
        C c;
        std::atomic<bool> start{false};
        W result = W::WouldBlock;
        auto wait = [&] { while (!start.load(std::memory_order_acquire)) std::this_thread::yield(); };
        std::thread writer([&] { wait(); result = c.try_write_batch(std::array<std::int64_t, 3>{lo, 0, hi}); });
        std::thread closer([&] { wait(); assert(c.close()); });
        start.store(true, std::memory_order_release);
        writer.join(); closer.join();
        assert(c.closed());
        if (result == W::Written) {
            assert(c.size() == 3 && c.try_read() == lo && c.try_read() == 0 && c.try_read() == hi);
        } else { assert(result == W::Closed && c.size() == 0); }
        assert(c.try_read_result().status == C::ReadStatus::Eof);
        assert(c.try_write_result(1) == W::Closed);
        assert(c.try_write_batch(std::array<std::int64_t, 0>{}) == W::Closed);
    }
}

int main() {
    unsigned traces = 0, steps = 0;
    histories<1>(traces, steps); histories<2>(traces, steps); histories<3>(traces, steps);
    assert(traces == 4662 && steps == 17730);
    notification_and_failure(); close_races();
    std::printf("NATIVE_BATCH_PARITY_PASS histories=%u steps=%u races=200 HOST_ONLY\n", traces, steps);
}
