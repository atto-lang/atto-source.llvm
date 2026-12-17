#include "OwnedVersionedLeftRightSnapshotV1.h"
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <thread>

using Word = std::uint64_t;
using Value = std::array<Word, 4>;
using Store = oreslang::OwnedVersionedLeftRightSnapshotV1<Value, 4>;
void require(bool ok) { if (!ok) std::abort(); }
void verify(const Store::Snapshot& s) {
    const auto v = s.value();
    require(v[0] + v[1] + v[2] == s.revision());
    require(v[3] == ~s.revision());
}
int main() {
    Store store({0, 0, 0, ~Word(0)});
    constexpr Word rounds = 5000;
    std::atomic<unsigned> ready{0}, first_tokens{0}, finished{0};
    std::atomic<bool> start{false};
    std::atomic<Word> stale{0}, reads{0};
    auto writer = [&](unsigned id) {
        ++ready;
        while (!start.load()) std::this_thread::yield();
        auto token = store.try_read(id);
        require(token && token->revision() == 0);
        ++first_tokens;
        while (first_tokens.load() != 3) std::this_thread::yield();
        for (Word n = 0; n < rounds; ++n) {
            for (;;) {
                require(token.has_value());
                verify(*token);
                auto v = token->value();
                ++v[id];
                v[3] = ~(token->revision() + 1);
                const auto result = store.try_publish_if(*token, v);
                if (result == Store::Publish::published) break;
                if (result == Store::Publish::stale) {
                    ++stale;
                    token = store.try_read(id);
                } else {
                    require(result == Store::Publish::busy || result == Store::Publish::repair_pending);
                    store.try_step_budgeted(1);
                    std::this_thread::yield();
                }
            }
            token = store.try_read(id);
        }
        ++finished;
    };
    std::thread w0(writer, 0), w1(writer, 1), w2(writer, 2);
    std::thread reader([&] {
        ++ready;
        while (!start.load()) std::this_thread::yield();
        Word last = 0;
        do {
            auto s = store.try_read(3);
            require(s && s->revision() >= last);
            verify(*s);
            last = s->revision();
            ++reads;
        } while (finished.load() != 3);
    });
    std::thread helper([&] {
        ++ready;
        while (!start.load()) std::this_thread::yield();
        while (finished.load() != 3) {
            store.try_step_budgeted(1);
            std::this_thread::yield();
        }
    });
    while (ready.load() != 5) std::this_thread::yield();
    start.store(true);
    w0.join(); w1.join(); w2.join(); reader.join(); helper.join();
    auto end = store.try_read(0);
    require(end && end->revision() == 3 * rounds);
    require(end->value() == Value{rounds, rounds, rounds, ~(3 * rounds)});
    require(stale.load() >= 2 && reads.load() > 0);
    auto step = store.try_step();
    require(step == Store::Step::idle || step == Store::Step::repaired);
    // Two proposals from the same final admissible revision: exactly one wins.
    constexpr auto max = std::numeric_limits<Word>::max();
    Store boundary({1, 2, 3, 4}, max - 1);
    auto base = boundary.try_read(0);
    require(base.has_value());
    std::atomic<unsigned> winners{0}, losers{0};
    auto race = [&](Word value) {
        for (;;) {
            auto result = boundary.try_publish_if(*base, {value, 2, 3, 4});
            if (result == Store::Publish::busy) { std::this_thread::yield(); continue; }
            if (result == Store::Publish::published) ++winners;
            else { require(result == Store::Publish::stale); ++losers; }
            break;
        }
    };
    std::thread b0(race, 7), b1(race, 8);
    b0.join(); b1.join();
    require(winners == 1 && losers == 1);
    auto final = boundary.try_read(0);
    require(final && final->revision() == max);
    require(final->value()[0] == 7 || final->value()[0] == 8);
    require(boundary.try_publish_if(*final, {0, 0, 0, 0}) == Store::Publish::exhausted);
    require(boundary.try_step() == Store::Step::repaired);
    require(boundary.try_publish_if(*final, {0, 0, 0, 0}) == Store::Publish::exhausted);
    require(boundary.try_read(0)->value() == final->value());
    std::cout << "MULTIWRITER_PASS publications=" << 3 * rounds << " stale=" << stale.load() << " reads=" << reads.load() << '\n';
}
