// Host-only structural supervisor handoff. Not emitted Atto/LLVM runtime code.
#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <thread>

struct FrozenLedger {
    std::uint64_t path = 17;
    std::uint64_t original = 0, secondary = 0, primary = 0;
    unsigned ordinary = 0;
    bool sealed = false, reserved = false;
    unsigned responsibility() const noexcept { return ordinary + (sealed ? 1u : 0u); }
};

class Handoff {
    enum Phase : unsigned { local, offered, claimed };
    static_assert(std::atomic<unsigned>::is_always_lock_free);
    FrozenLedger const* const ledger_;
    std::atomic<unsigned> phase_{local};
public:
    explicit Handoff(FrozenLedger const& ledger) noexcept : ledger_(&ledger) {}
    // Only the actor owner calls offer. The frozen ledger must outlive the claim.
    bool offer(std::uint64_t expected_path) noexcept {
        if (ledger_->path != expected_path || !ledger_->sealed || ledger_->reserved) return false;
        unsigned expected = local;
        return phase_.compare_exchange_strong(expected, offered, std::memory_order_release, std::memory_order_relaxed);
    }
    FrozenLedger const* claim() noexcept {
        unsigned expected = offered;
        return phase_.compare_exchange_strong(expected, claimed, std::memory_order_acquire, std::memory_order_relaxed)
            ? ledger_ : nullptr;
    }
    bool complete() const noexcept { return phase_.load(std::memory_order_acquire) == claimed; }
};

static void check(bool value) { if (!value) std::abort(); }
struct Round {
    FrozenLedger ledger;
    Handoff handoff{ledger};
    std::atomic<unsigned> winners{0};
};
int main() {
    constexpr unsigned rounds = 2000, contenders = 4;
    std::array<Round, rounds> cases{};
    std::barrier rendezvous(contenders + 1);
    std::array<std::thread, contenders> workers;
    for (auto& worker : workers) worker = std::thread([&] {
        for (unsigned i=0;i<rounds;++i) {
            auto& r=cases[i];
            rendezvous.arrive_and_wait();
            while (!r.handoff.complete()) {
                if (auto const* received = r.handoff.claim()) {
                    check(received == &r.ledger);
                    check(received->sealed && !received->reserved);
                    check(received->original == 2ull*i+1 && received->secondary == 2ull*i+2);
                    check(received->primary == received->original && received->responsibility() == 2);
                    r.winners.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                std::this_thread::yield();
            }
            check(r.handoff.claim() == nullptr);
            rendezvous.arrive_and_wait();
        }
    });
    for (unsigned i=0;i<rounds;++i) {
        auto& r=cases[i];
        check(r.handoff.claim() == nullptr && !r.handoff.offer(17));
        rendezvous.arrive_and_wait();
        r.ledger.original=2ull*i+1;
        r.ledger.secondary=2ull*i+2;
        r.ledger.primary=r.ledger.original;
        r.ledger.ordinary=1;
        r.ledger.reserved=true;
        r.ledger.sealed=true;
        check(!r.handoff.offer(17));
        r.ledger.reserved=false;
        check(!r.handoff.offer(18));
        check(r.handoff.offer(17));
        check(!r.handoff.offer(17));
        rendezvous.arrive_and_wait();
        check(r.winners.load(std::memory_order_relaxed)==1 && r.handoff.complete());
        check(r.handoff.claim()==nullptr && r.ledger.responsibility()==2);
    }
    for (auto& worker : workers) worker.join();
    std::cout << "PASS 2000 four-contender supervisor handoffs; HOST_ONLY\n";
}
