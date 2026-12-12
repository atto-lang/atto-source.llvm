#define ATTO_LEDGER_FINAL_GENERATION_TEST 1
#include "PhysicalReservationLedgerV1.hpp"
#include <array>
#include <barrier>
#include <cassert>
#include <cstdio>
#include <limits>
#include <thread>

namespace atto_reservation_v1 {
struct BoundaryTestAccess {
    template<std::size_t N>
    static void seed(Ledger<N>& ledger) {
        assert(ledger.used() == 0);
        for (auto& e : ledger.entries_) {
            assert(e.charge == 0);
            e.generation = std::numeric_limits<std::uint64_t>::max() - 1;
        }
    }
};
}

int main() {
    using namespace atto_reservation_v1;
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    constexpr unsigned rounds = 128;
    for (unsigned round = 0; round < rounds; ++round) {
        Ledger<2> ledger(max), foreign(max);
        BoundaryTestAccess::seed(ledger);
        auto a = ledger.reserve(max / 2 + 1);
        auto b = ledger.reserve(max / 2);
        assert(a && b && ledger.used() == max);
        assert(!ledger.reserve(1) && !foreign.acknowledge_reclaim(*a));
        std::barrier start(2);
        std::array<bool, 2> result{};
        std::thread first([&] { start.arrive_and_wait(); result[0] = ledger.acknowledge_reclaim(*a); });
        std::thread second([&] { start.arrive_and_wait(); result[1] = ledger.acknowledge_reclaim(*b); });
        first.join();
        second.join();
        assert(result[0] && result[1]);
        assert(ledger.used() == 0 && foreign.used() == 0);
        assert(!ledger.reserve(1));
        assert(!ledger.acknowledge_reclaim(*a) && !ledger.acknowledge_reclaim(*b));
    }
    for (unsigned round = 0; round < rounds; ++round) {
        Ledger<1> ledger(max);
        BoundaryTestAccess::seed(ledger);
        auto receipt = ledger.reserve(max);
        assert(receipt);
        std::barrier start(2);
        std::array<bool, 2> result{};
        std::thread first([&] { start.arrive_and_wait(); result[0] = ledger.acknowledge_reclaim(*receipt); });
        std::thread second([&] { start.arrive_and_wait(); result[1] = ledger.acknowledge_reclaim(*receipt); });
        first.join();
        second.join();
        assert(result[0] != result[1]);
        assert(ledger.used() == 0 && !ledger.reserve(1));
    }
    std::puts("LEDGER_FINAL_GENERATION_PASS sibling_rounds=128 duplicate_rounds=128");
}
