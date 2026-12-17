// Host-only owned-storage reference; not production actor lowering or authentication.
#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>

struct Identity {
    std::uint64_t path, actor, incarnation;
    bool operator==(const Identity&) const = default;
};
struct Ledger {
    Identity identity;
    std::string original, secondary;
    unsigned ordinary;
    bool sealed, reserved;
    unsigned responsibility() const noexcept { return ordinary + (sealed ? 1u : 0u); }
};

// The host must retain this anchor until an independently verified disposition.
// No reset, release or reuse API. Publication consumes a uniquely owned immutable
// value; a caller must not retain mutable aliases. Setup may allocate.
class Anchor {
    enum Phase : unsigned { local, offered, claimed };
    static_assert(std::atomic<unsigned>::is_always_lock_free);
    struct Cell {
        const Identity identity;
        std::atomic<unsigned> phase{local};
        std::unique_ptr<const Ledger> held;
        explicit Cell(Identity id) noexcept : identity(id) {}
    };
    std::shared_ptr<Cell> cell_;
    bool bound_ = false;
    static std::shared_ptr<const Ledger> view(const std::shared_ptr<Cell>& c) noexcept {
        return std::shared_ptr<const Ledger>(c, c->held.get());
    }
public:
    enum class Refusal { accepted, invalid, foreign, not_sealed, occupied };
    class Publisher {
        friend class Anchor;
        std::shared_ptr<Cell> cell_;
        explicit Publisher(std::shared_ptr<Cell> c) noexcept : cell_(std::move(c)) {}
    public:
        Publisher(Publisher&&) noexcept = default;
        Publisher& operator=(Publisher&&) noexcept = default;
        Publisher(const Publisher&) = delete;
        Publisher& operator=(const Publisher&) = delete;
        // One publisher, single owner thread. On failure the caller retains value.
        Refusal offer(std::unique_ptr<const Ledger>& value) noexcept {
            if (!cell_ || !value) return Refusal::invalid;
            if (cell_->identity != value->identity) return Refusal::foreign;
            if (!value->sealed || value->reserved) return Refusal::not_sealed;
            if (cell_->phase.load(std::memory_order_acquire) != local) return Refusal::occupied;
            cell_->held = std::move(value);
            cell_->phase.store(offered, std::memory_order_release);
            return Refusal::accepted;
        }
    };
    class Receiver {
        friend class Anchor;
        std::shared_ptr<Cell> cell_;
        explicit Receiver(std::shared_ptr<Cell> c) noexcept : cell_(std::move(c)) {}
    public:
        // The winning receipt pins the cell and its immutable ledger even if
        // every endpoint and the host anchor is subsequently destroyed.
        std::shared_ptr<const Ledger> claim() const noexcept {
            if (!cell_) return {};
            unsigned expected = offered;
            if (!cell_->phase.compare_exchange_strong(expected, claimed,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) return {};
            return view(cell_);
        }
        bool complete() const noexcept {
            return cell_ && cell_->phase.load(std::memory_order_acquire) == claimed;
        }
    };
    explicit Anchor(Identity id) : cell_(std::make_shared<Cell>(id)) {}
    Anchor(const Anchor&) = delete;
    Anchor& operator=(const Anchor&) = delete;
    std::optional<Publisher> bind() noexcept {
        if (bound_) return std::nullopt;
        bound_ = true;
        return Publisher(cell_);
    }
    Receiver receiver() const noexcept { return Receiver(cell_); }
    // Trusted host observation, not another acquisition or disposition.
    std::shared_ptr<const Ledger> retained() const noexcept {
        if (cell_->phase.load(std::memory_order_acquire) == local) return {};
        return view(cell_);
    }
};

static void check(bool ok) { if (!ok) std::abort(); }
static std::unique_ptr<const Ledger> make(Identity id, bool sealed = true, bool reserved = false) {
    return std::make_unique<const Ledger>(Ledger{id, std::string(80, 'p'), std::string(80, 's'), 1, sealed, reserved});
}
static void lifecycle() {
    for (std::uint64_t i=1;i<=1000;++i) {
        Identity id{17, 42, i};
        std::shared_ptr<const Ledger> receipt;
        const Ledger* exact = nullptr;
        const char* payload = nullptr;
        {
            Anchor root(id);
            check(!root.retained() && !root.receiver().claim());
            auto publisher = root.bind();
            check(publisher.has_value() && !root.bind());
            auto foreign = make({17, 42, i+1});
            auto* foreign_ptr = foreign.get();
            check(publisher->offer(foreign) == Anchor::Refusal::foreign && foreign.get() == foreign_ptr);
            auto unsealed = make(id, false);
            check(publisher->offer(unsealed) == Anchor::Refusal::not_sealed && unsealed);
            auto reserved = make(id, true, true);
            check(publisher->offer(reserved) == Anchor::Refusal::not_sealed && reserved);
            auto value = make(id);
            exact = value.get(); payload = value->secondary.data();
            check(publisher->offer(value) == Anchor::Refusal::accepted && !value);
            auto later = make(id);
            auto* later_ptr = later.get();
            check(publisher->offer(later) == Anchor::Refusal::occupied && later.get() == later_ptr);
            publisher.reset(); // Actor endpoint destroyed before claim.
            check(root.retained().get() == exact);
            { auto first = root.receiver(); receipt = first.claim(); check(first.complete()); }
            check(receipt.get() == exact && receipt->secondary.data() == payload);
            check(!root.receiver().claim());
            receipt.reset(); // The host root, not the claimant, retains responsibility.
            check(root.retained().get() == exact && root.retained()->responsibility() == 2);
            receipt = root.retained();
        } // Receipt pins exact storage beyond host-root destruction (not a disposal policy).
        check(receipt.get() == exact && receipt->secondary.data() == payload);
        check(receipt->identity == id && receipt->original == std::string(80, 'p'));
    }
}
struct Round {
    std::unique_ptr<Anchor> root;
    std::optional<Anchor::Publisher> publisher;
    std::atomic<unsigned> winners{0};
};
static void races() {
    constexpr unsigned rounds=2000, contenders=4;
    std::array<Round, rounds> cases{};
    for (unsigned i=0;i<rounds;++i) {
        cases[i].root=std::make_unique<Anchor>(Identity{17,42,i+1});
        cases[i].publisher=cases[i].root->bind();
    }
    std::barrier gate(contenders+1);
    std::array<std::thread, contenders> workers;
    for(auto& worker:workers) worker=std::thread([&] {
        for(unsigned i=0;i<rounds;++i) {
            auto& r=cases[i];
            auto receiver=r.root->receiver();
            gate.arrive_and_wait();
            while(!receiver.complete()) {
                if(auto receipt=receiver.claim()) {
                    check(receipt->identity == Identity{17,42,i+1});
                    check(receipt->original.size()==80 && receipt->secondary.size()==80);
                    check(receipt->responsibility()==2);
                    r.winners.fetch_add(1,std::memory_order_relaxed);
                    break;
                }
                std::this_thread::yield();
            }
            check(!receiver.claim());
            gate.arrive_and_wait();
        }
    });
    for(unsigned i=0;i<rounds;++i) {
        auto& r=cases[i];
        gate.arrive_and_wait();
        auto value=make({17,42,i+1});
        auto* exact=value.get();
        check(r.publisher->offer(value)==Anchor::Refusal::accepted && !value);
        r.publisher.reset();
        gate.arrive_and_wait();
        check(r.winners.load(std::memory_order_relaxed)==1);
        check(r.root->retained().get()==exact && r.root->retained()->responsibility()==2);
        check(!r.root->receiver().claim());
    }
    for(auto& worker:workers) worker.join();
}
int main() {
    lifecycle(); races();
    std::cout << "PASS 1000 anchor lifetime cases; 2000 four-contender ownership races; HOST_ONLY\n";
}
