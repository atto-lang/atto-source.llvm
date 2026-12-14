#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <thread>

// Fixed three-slot host reference. A snapshot binds actor, CONTROL and output
// identities together; this is not a production native actor registry.
struct Entry {
    std::uint64_t generation, actor, control, output;
    bool retired() const { return actor == 0; }
    bool valid() const {
        return generation > 0 && ((actor == 0 && control == 0 && output == 0) ||
                                  (actor != 0 && control != 0 && output != 0));
    }
    bool operator==(const Entry&) const = default;
};
using View = std::array<Entry, 3>;
class Registry {
    std::atomic<std::shared_ptr<const View>> current_;
public:
    class Prepared {
        friend class Registry;
        const Registry* owner_;
        std::uint64_t episode_;
        std::shared_ptr<const View> before_, after_;
        Prepared(const Registry* owner, std::uint64_t episode,
                 std::shared_ptr<const View> before, std::shared_ptr<const View> after)
            : owner_(owner), episode_(episode), before_(std::move(before)), after_(std::move(after)) {}
    };
    explicit Registry(View initial) : current_(std::make_shared<const View>(initial)) {}
    auto snapshot() const { return current_.load(); }
    std::unique_ptr<Prepared> prepare(std::uint64_t episode, std::array<std::uint64_t, 2> old,
                                      const std::array<Entry, 2>& next) {
        if (episode == 0) return {};
        auto before = snapshot();
        auto after = *before;
        for (unsigned i = 0; i < 2; ++i) {
            const auto& previous = after[i + 1];
            const auto& replacement = next[i];
            if (!previous.retired() || previous.generation != old[i] || !replacement.valid() ||
                replacement.retired() || replacement.generation <= old[i]) return {};
            after[i + 1] = replacement;
        }
        for (unsigned i = 0; i < after.size(); ++i) for (unsigned j = i + 1; j < after.size(); ++j) {
            if (after[i].retired() || after[j].retired()) continue;
            if (after[i].actor == after[j].actor || after[i].control == after[j].control ||
                after[i].output == after[j].output) return {};
        }
        return std::unique_ptr<Prepared>(new Prepared(this, episode, before, std::make_shared<const View>(after)));
    }
    bool commit(const Prepared& p, std::uint64_t episode) {
        if (p.owner_ != this || p.episode_ != episode) return false;
        auto expected = p.before_;
        return current_.compare_exchange_strong(expected, p.after_);
    }
};
static void check(bool ok) { if (!ok) std::abort(); }
int main() {
    constexpr unsigned rounds = 256, reads = 512;
    const Entry untouched{7, 1, 1, 1}, oldA{8, 0, 0, 0}, oldB{9, 0, 0, 0};
    const Entry a{10, 2, 2, 2}, b{11, 3, 3, 3}, c{12, 4, 4, 4}, d{13, 5, 5, 5};
    for (unsigned round = 0; round < rounds; ++round) {
        Registry registry({untouched, oldA, oldB}), foreign({untouched, oldA, oldB});
        auto before = registry.snapshot();
        check(!registry.prepare(1, {8, 7}, {a, b}));
        check(!registry.prepare(1, {8, 9}, {a, Entry{11, 0, 0, 0}}));
        check(!registry.prepare(1, {8, 9}, {a, Entry{9, 3, 3, 3}}));
        check(!registry.prepare(1, {8, 9}, {a, a}));
        check(!registry.prepare(1, {8, 9}, {a, Entry{11, 1, 3, 3}}));
        check(!registry.prepare(1, {8, 9}, {a, Entry{11, 3, 0, 3}}));
        check(registry.snapshot() == before);
        auto p = registry.prepare(1, {8, 9}, {a, b});
        auto q = registry.prepare(2, {8, 9}, {c, d});
        check(p && q && registry.snapshot() == before);
        check(!foreign.commit(*p, 1) && !registry.commit(*p, 2));
        std::barrier start(4);
        bool first = false, second = false;
        auto read = [&] {
            start.arrive_and_wait();
            for (unsigned i = 0; i < reads; ++i) {
                auto view = registry.snapshot();
                check((*view)[0] == untouched);
                check(((*view)[1] == oldA && (*view)[2] == oldB) ||
                      ((*view)[1] == a && (*view)[2] == b) || ((*view)[1] == c && (*view)[2] == d));
            }
        };
        std::thread t1([&] { start.arrive_and_wait(); first = registry.commit(*p, 1); });
        std::thread t2([&] { start.arrive_and_wait(); second = registry.commit(*q, 2); });
        std::thread r1(read), r2(read);
        t1.join(); t2.join(); r1.join(); r2.join();
        check(first != second);
        auto after = registry.snapshot();
        check((*after)[1] == (first ? a : c) && (*after)[2] == (first ? b : d));
        check((*before)[1] == oldA && (*before)[2] == oldB);
        check(!registry.commit(*p, 1) && !registry.commit(*q, 2));
        check(registry.snapshot() == after);
    }
    std::cout << "PASS NATIVE_COHORT_PUBLICATION rounds=" << rounds << " competing_commits=" << rounds * 2
              << " reader_snapshots=" << rounds * reads * 2 << " denied_preparations=" << rounds * 6 << '\n';
}
