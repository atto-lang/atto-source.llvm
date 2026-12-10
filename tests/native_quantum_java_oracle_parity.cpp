#include "oreslang/runtime/SourceCooperationQuantum.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

// Replay the exact Java SourceQuantumRefinementProbe trace (blob
// 4d803c2e7173689fa064b126c6e14802bca923d9, atto-source.java #2372).
// Tests the native host helper, not compiled guest scheduling or concurrency.
namespace {
using I = std::int64_t;
using U = std::uint64_t;
constexpr I limit = 2'000'000;
constexpr I max_i = std::numeric_limits<I>::max();
constexpr I min_i = std::numeric_limits<I>::min();
U transitions{}, tickets{}, requests{}, clock_reads{};
struct Clock {
    using rep = I;
    using period = std::nano;
    using duration = std::chrono::nanoseconds;
    using time_point = std::chrono::time_point<Clock>;
    [[maybe_unused]] static constexpr bool is_steady = true;
    static inline I value{};
    static inline U reads{};
    static time_point now() noexcept {
        ++reads;
        return time_point(duration(value));
    }
};
using Quantum = oreslang::runtime::BasicSourceCooperationQuantum<Clock>;

// Exact OpenJDK SplittableRandom(seed) nextInt(bound) stream.
// Unsigned wrapping implements Java's defined two's-complement arithmetic.
struct TraceRandom {
    U seed;
    std::uint32_t next() noexcept {
        seed += UINT64_C(0x9e3779b97f4a7c15);
        U z = seed;
        z = (z ^ (z >> 33)) * UINT64_C(0x62a9d9ed799705f5);
        z = (z ^ (z >> 28)) * UINT64_C(0xcb24d0a5c88c35b3);
        return static_cast<std::uint32_t>(z >> 32);
    }
    std::uint32_t bounded(std::uint32_t n) noexcept {
        const auto mask = n - 1;
        auto x = next();
        if ((n & mask) == 0) return x & mask;
        for (;;) {
            const auto u = x >> 1;
            const auto r = u % n;
            if (static_cast<U>(u) + mask - r <= UINT32_C(0x7fffffff))
                return r;
            x = next();
        }
    }
};

struct Oracle {
    std::uint32_t cap;
    U total{}, start_edge{}, reads{1};
    I start_time, last_cooperate;
    bool ticket{}, pending{}, acknowledged{};
    U count() const noexcept { return total - start_edge; }
    bool exit() const noexcept {
        return pending || (!acknowledged && count() >= cap);
    }
    // Signed subtraction with prechecked bounds, unlike the native
    // implementation's unsigned arithmetic. Equivalent to Java BigInteger
    // oracle on this domain, with no signed-overflow UB.
    static I elapsed(I now, I then) noexcept {
        if (now < then || (then < 0 && now > max_i + then)) return max_i;
        return now - then;
    }
};

struct Case {
    Oracle o;
    Quantum q;
    static std::uint32_t init(std::uint32_t cap, I initial) noexcept {
        Clock::value = initial;
        Clock::reads = 0;
        return cap;
    }
    Case(std::uint32_t cap, I initial)
        : o{cap, 0, 0, 1, initial, initial},
          q(init(cap, initial), Clock::duration(limit)) { verify(); }
    template<class A, class B>
    void equal(A a, B b, const char* name) const {
        if (a != b) throw std::runtime_error(std::string(name) +
            " cap=" + std::to_string(o.cap) +
            " step=" + std::to_string(transitions));
    }
    void verify() const {
        equal(q.completedBackedgesThisDispatch(), o.count(), "count");
        equal(q.hasPendingHandoff(), o.pending, "pending");
        equal(q.pendingHandoffOnNoYieldExit(), o.exit(), "exit observation");
        equal(Clock::reads, o.reads, "clock reads");
    }
    void step(int action, I now) {
        Clock::value = now;
        ++transitions;
        switch (action) {
        case 0:
            ++o.total;
            o.ticket = o.total % 128 == 0;
            equal(q.completedBackedgeNeedsCheck(), o.ticket, "poll ticket");
            if (o.ticket) ++tickets;
            break;
        case 1:
            o.pending = o.exit();
            o.acknowledged = false;
            o.start_edge = o.total;
            o.start_time = now;
            o.ticket = false;
            ++o.reads;
            q.beginDispatch();
            break;
        case 2: case 3: {
            bool expected = false;
            if (o.ticket) {
                o.ticket = false;
                expected = o.pending || action == 3 || o.count() >= o.cap;
                if (!expected) {
                    ++o.reads;
                    expected = Oracle::elapsed(now, o.start_time) >= limit;
                }
                o.pending |= expected;
            }
            equal(q.shouldCooperateAtCheck(action == 3), expected, "handoff check");
            if (expected) ++requests;
            break;
        }
        case 4:
            o.last_cooperate = now;
            o.ticket = o.pending = false;
            o.acknowledged = true;
            ++o.reads;
            q.recordedCooperate();
            break;
        case 5:
            ++o.reads;
            equal(q.timeSinceLastCooperate().count(),
                  Oracle::elapsed(now, o.last_cooperate), "cooperation time");
            break;
        case 6:
            equal(q.pendingHandoffOnNoYieldExit(), o.exit(), "no-yield read");
            break;
        default:
            throw std::runtime_error("invalid action");
        }
        verify();
    }
};
}

int main() {
    constexpr std::array<I, 8> times{min_i, -1, 0, 1, limit - 1, limit, limit + 1, max_i};
    for (std::uint32_t cap : {128u, 129u, 512u, 65536u}) {
        for (I initial : times) {
            Case c(cap, initial);
            for (std::uint32_t i = 0; i < cap + 128; ++i) c.step(0, initial);
            c.step(2, initial); c.step(3, initial); c.step(6, initial);
            c.step(1, initial); c.step(4, initial); c.step(1, initial);
            for (int i = 0; i < 127; ++i) c.step(0, initial);
            c.step(1, initial);
            for (int i = 0; i < 257; ++i) {
                c.step(0, initial); c.step(2, initial); c.step(3, initial);
            }
            for (I now : times) {
                c.step(1, initial);
                for (int i = 0; i < 128; ++i) c.step(0, now);
                c.step(2, now); c.step(2, now); c.step(5, now); c.step(4, now);
            }
            TraceRandom random{U{0x492b} + cap + static_cast<U>(initial)};
            for (int i = 0; i < 50'000; ++i) {
                const auto draw = random.bounded(100);
                const int action = draw < 87 ? 0 : draw < 90 ? 1 : draw < 94 ? 2 :
                    draw < 96 ? 3 : draw < 97 ? 4 : draw < 98 ? 5 : 6;
                c.step(action, times[random.bounded(8)]);
            }
            clock_reads += Clock::reads;
        }
    }
    if (transitions != 2197544 || tickets != 15387 || requests != 757 ||
        clock_reads != 81813)
        throw std::runtime_error("trace totals diverge from Java receipt");
    std::cout << "SOURCE_QUANTUM_PUBLIC_API_REFINEMENT transitions=" << transitions
              << " tickets=" << tickets << " requests=" << requests
              << " clock_reads=" << clock_reads << '\n';
}
