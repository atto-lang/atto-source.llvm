#include "PhysicalReservationLedgerV1.hpp"
#include <array>
#include <cassert>
#include <barrier>
#include <cstdio>
#include <thread>
#include <utility>

int main() {
    using L = atto_reservation_v1::Ledger<1>;
    constexpr unsigned rounds = 256;
    for (unsigned i = 0; i < rounds; ++i) {
        L owner(7), foreign(7);
        auto receipt = owner.reserve(7);
        auto unrelated = foreign.reserve(7);
        assert(receipt && unrelated);
        std::barrier start(3);
        std::array<bool, 3> result{};
        auto settle = [&](unsigned index, L& ledger) {
            start.arrive_and_wait();
            result[index] = ledger.acknowledge_reclaim(*receipt);
        };
        std::thread a(settle, 0, std::ref(owner));
        std::thread b(settle, 1, std::ref(owner));
        std::thread c(settle, 2, std::ref(foreign));
        a.join(); b.join(); c.join();
        assert(result[0] != result[1] && !result[2]);
        assert(owner.used() == 0 && foreign.used() == 7);
        auto next = owner.reserve(7);
        assert(next);
        assert(!owner.acknowledge_reclaim(*receipt));
        auto stale = std::move(*receipt);
        assert(!owner.acknowledge_reclaim(stale));
        assert(!owner.acknowledge_reclaim(*receipt));
        assert(owner.used() == 7);
        assert(owner.acknowledge_reclaim(*next));
        assert(foreign.acknowledge_reclaim(*unrelated));
        assert(owner.used() == 0 && foreign.used() == 0);
    }
    std::printf("RECEIPT_CONCURRENCY_PASS rounds=%u calls=%u\n", rounds, 3 * rounds);
}
