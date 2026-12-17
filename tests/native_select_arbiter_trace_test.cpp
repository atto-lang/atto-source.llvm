// Host runtime only. Shared seven-operation late-arm oracle, no guest claim.
#include "oreslang/runtime/NativeSelectArbiter.hpp"
#include <array>
#include <atomic>
#include <barrier>
#include <thread>
#include <cstdlib>
#include <iostream>
using oreslang::runtime::NativeSelectArbiter;
static void need(bool v) { if (!v) std::abort(); }
static void two_case_trace() {
    constexpr int traces = 16807;
    int edges = 0;
    for (int trace = 0; trace < traces; ++trace) {
        NativeSelectArbiter<2> select;
        std::array regs{select.register_case(0), select.register_case(1)};
        std::array<int,2> armed{}, revoked{};
        int expected = -1, bits = trace, callbacks = 0, expected_callbacks = 0;
        auto verify = [&] {
            const auto winner = select.winner();
            need(winner.has_value() == (expected >= 0));
            if (winner) need(*winner == static_cast<std::size_t>(expected));
            need(select.is_cancelled() == (expected == -2));
            int unarmed = 0;
            for (int i = 0; i < 2; ++i) {
                const bool loser = expected != -1 && expected != i;
                need(regs[i].is_winner() == (expected == i));
                need(revoked[i] == (loser && armed[i] ? 1 : 0));
                if (loser && !armed[i]) ++unarmed;
            }
            need(select.unarmed_loser_count() == static_cast<std::size_t>(unarmed));
            need(callbacks == expected_callbacks);
        };
        for (int step = 0; step < 5; ++step) {
            const int action = bits % 7; bits /= 7;
            if (action < 2) {
                if (!armed[action]) {
                    armed[action] = 1;
                    regs[action].arm([&, action] { ++revoked[action]; });
                }
            } else if (action < 6) {
                const int i = (action - 2) % 2;
                const bool succeeds = action >= 4;
                const bool pending = expected == -1;
                if (pending) ++expected_callbacks;
                need(regs[i].try_win_if([&] { ++callbacks; return succeeds; }) ==
                     (pending && succeeds));
                if (pending && succeeds) expected = i;
            } else {
                const bool pending = expected == -1;
                need(select.cancel() == pending);
                if (pending) expected = -2;
            }
            verify(); ++edges;
        }
        if (expected == -1) { need(select.cancel()); expected = -2; }
        for (int i = 0; i < 2; ++i) if (!armed[i]) {
            armed[i] = 1; regs[i].arm([&, i] { ++revoked[i]; });
        }
        verify();
    }
    need(edges == 84035);
    std::cout << "NATIVE_SELECT_ARBITER_TRACE_PASS traces=" << traces
              << " transitions=" << edges << '\n';
}

static void three_case_trace() {
    constexpr int traces = 100000;
    int edges = 0;
    for (int trace = 0; trace < traces; ++trace) {
        NativeSelectArbiter<3> select;
        std::array regs{select.register_case(0), select.register_case(1), select.register_case(2)};
        std::array<int,3> armed{}, revoked{};
        int expected = -1, bits = trace, callbacks = 0, expected_callbacks = 0;
        auto verify = [&] {
            const auto winner = select.winner();
            need(winner.has_value() == (expected >= 0));
            if (winner) need(*winner == static_cast<std::size_t>(expected));
            need(select.is_cancelled() == (expected == -2));
            int unarmed = 0;
            for (int i = 0; i < 3; ++i) {
                const bool loser = expected != -1 && expected != i;
                need(regs[i].is_winner() == (expected == i));
                need(revoked[i] == (loser && armed[i] ? 1 : 0));
                if (loser && !armed[i]) ++unarmed;
            }
            need(select.unarmed_loser_count() == static_cast<std::size_t>(unarmed));
            need(callbacks == expected_callbacks);
        };
        for (int step = 0; step < 5; ++step) {
            const int action = bits % 10; bits /= 10;
            if (action < 3) {
                if (!armed[action]) {
                    armed[action] = 1;
                    regs[action].arm([&, action] { ++revoked[action]; });
                }
            } else if (action < 9) {
                const int i = (action - 3) % 3;
                const bool succeeds = action >= 6;
                const bool pending = expected == -1;
                if (pending) ++expected_callbacks;
                need(regs[i].try_win_if([&] { ++callbacks; return succeeds; }) ==
                     (pending && succeeds));
                if (pending && succeeds) expected = i;
            } else {
                const bool pending = expected == -1;
                need(select.cancel() == pending);
                if (pending) expected = -2;
            }
            verify(); ++edges;
        }
        if (expected == -1) { need(select.cancel()); expected = -2; }
        for (int i = 0; i < 3; ++i) if (!armed[i]) {
            armed[i] = 1; regs[i].arm([&, i] { ++revoked[i]; });
        }
        verify();
    }
    need(edges == 500000);
    std::cout << "NATIVE_SELECT_THREE_CASE_TRACE_PASS traces=" << traces
              << " transitions=" << edges << '\n';
}


static void concurrent_commit_cancel_arm() {
    for (int round = 0; round < 256; ++round) {
        NativeSelectArbiter<3> select;
        std::array regs{select.register_case(0), select.register_case(1), select.register_case(2)};
        std::array<std::atomic<int>,3> revoked{};
        std::atomic<int> calls{0}, wins{0}, cancels{0};
        std::barrier start(4);
        regs[0].arm([&] { ++revoked[0]; });
        std::thread first([&] { start.arrive_and_wait();
            if (regs[0].try_win_if([&] { ++calls; return true; })) ++wins; });
        std::thread second([&] { start.arrive_and_wait();
            regs[1].arm([&] { ++revoked[1]; });
            if (regs[1].try_win_if([&] { ++calls; return true; })) ++wins; });
        std::thread cancel([&] { start.arrive_and_wait();
            if (select.cancel()) ++cancels; });
        start.arrive_and_wait();
        first.join(); second.join(); cancel.join();
        regs[2].arm([&] { ++revoked[2]; });
        auto winner = select.winner();
        need(wins + cancels == 1);
        need(calls == wins);
        need(winner.has_value() == (wins == 1));
        need(select.is_cancelled() == (cancels == 1));
        need(!select.cancel() && !regs[2].try_win());
        for (std::size_t i = 0; i < 3; ++i)
            need(revoked[i] == (winner && *winner == i ? 0 : 1));
        need(select.unarmed_loser_count() == 0);
    }
    std::cout << "NATIVE_SELECT_COMMIT_CANCEL_RACE_PASS rounds=256\n";
}

int main() {
    concurrent_commit_cancel_arm(); two_case_trace(); three_case_trace(); }
