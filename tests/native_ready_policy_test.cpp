#include "NativeReadyPolicy.hpp"
#include <algorithm>
#include <cassert>
#include <iostream>
#include <vector>
using namespace oreslang;
using I = std::int64_t;
using D = ReadyDecision;

// Independent small-domain oracle: keep all successful timestamps and eagerly
// refill one tick at a time. No production ring or saturation arithmetic.
struct Oracle {
    ReadyPolicyConfig p;
    std::vector<I> times;
    I now = 0, credit;
    explicit Oracle(ReadyPolicyConfig cfg) : p(cfg), credit(p.burst * p.period) {}
    void tick() { ++now; if (p.burst) credit = std::min(p.burst * p.period, credit + p.rate); }
    bool ready() const {
        if (p.limit && times.size() >= static_cast<std::size_t>(p.limit)) return false;
        if (!times.empty() && now - times.back() < p.cooldown) return false;
        I n = 0;
        for (auto t : times) if (now - t < p.period) ++n;
        return (!p.rate || n < p.rate) && (!p.burst || credit >= p.period);
    }
    void verify_deadline(const NativeReadyPolicy<3>& state) const {
        auto prediction = state.next_eligible(now);
        if (p.limit && times.size() >= static_cast<std::size_t>(p.limit)) {
            assert(prediction.kind == ReadyDeadlineKind::exhausted);
            return;
        }
        Oracle copy = *this;
        while (!copy.ready() && copy.now - now < 8) copy.tick();
        assert(copy.ready());
        assert(prediction.tick == copy.now);
        assert(prediction.kind == (copy.now == now ? ReadyDeadlineKind::ready : ReadyDeadlineKind::future));
    }
    void commit() { times.push_back(now); if (p.burst) credit -= p.period; }
};
int main() {
    constexpr I M = std::numeric_limits<I>::max();
    std::uint64_t edges = 0, traces = 0;
    for (I r = 0; r <= 3; ++r) for (I p = (r ? 1 : 0); p <= (r ? 4 : 0); ++p)
    for (I b = 0; b <= r; ++b) for (I cd = 0; cd <= 2; ++cd) for (I lim = 0; lim <= 2; ++lim) {
        const ReadyPolicyConfig cfg{r,p,b,cd,lim};
        // Every length-6 sequence over tick, authorized attempt, losing attempt.
        for (unsigned seq = 0; seq < 729; ++seq) {
            NativeReadyPolicy<3> state(cfg); Oracle ref(cfg); unsigned digits = seq;
            for (unsigned j = 0; j < 6; ++j, digits /= 3) {
                assert((state.probe(ref.now) == D::eligible) == ref.ready());
                ref.verify_deadline(state);
                if (digits % 3 == 0) ref.tick();
                else if (digits % 3 == 1) {
                    bool expected = ref.ready();
                    assert(state.try_commit(ref.now, true) == expected);
                    if (expected) ref.commit();
                } else assert(!state.try_commit(ref.now, false));
                assert((state.probe(ref.now) == D::eligible) == ref.ready());
                ref.verify_deadline(state);
                ++edges;
            }
            ++traces;
        }
    }
    NativeReadyPolicy<128> a({100,1000,20,0,0}), sibling({100,1000,20,0,0});
    for (int i = 0; i < 20; ++i) assert(a.try_commit(0,true));
    assert(!a.try_commit(0,true) && !a.try_commit(9,true));
    assert(a.try_commit(10,true) && sibling.try_commit(0,true));
    for (I t = 20; t <= 800; t += 10) assert(a.try_commit(t,true));
    assert(!a.try_commit(999,true) && a.try_commit(1000,true));
    assert(a.probe(999) == D::invalid);
    NativeReadyPolicy<3> huge({3,M/2,2,0,0});
    assert(huge.try_commit(0,true) && huge.try_commit(0,true));
    assert(huge.try_commit(M,true)); // multiplication would overflow without saturation
    NativeReadyPolicy<3> invalid({3,M,2,0,0});
    assert(invalid.probe(0) == D::invalid && !invalid.try_commit(0,true));
    NativeReadyPolicy<3> excess({4,1,0,0,0});
    assert(excess.probe(0) == D::invalid);
    NativeReadyPolicy<3> once({0,0,0,0,1});
    assert(!once.try_commit(0,false) && once.try_commit(0,true) && !once.try_commit(M,true));
    NativeReadyPolicy<1> late({1,2,0,0,0});
    assert(late.try_commit(M-1,true));
    assert(late.next_eligible(M).kind == ReadyDeadlineKind::out_of_range);
    assert(late.next_eligible(M-2).kind == ReadyDeadlineKind::invalid);
    NativeReadyPolicy<1> exact({1,1,0,0,0});
    assert(exact.try_commit(M-1,true));
    assert(exact.next_eligible(M-1).tick == M);
    assert(exact.next_eligible(M).kind == ReadyDeadlineKind::ready);
    assert(once.next_eligible(M).kind == ReadyDeadlineKind::exhausted);
    assert(invalid.next_eligible(0).kind == ReadyDeadlineKind::invalid);
    std::cout << "READY_POLICY_HOST_PASS traces=" << traces << " transitions=" << edges << " deadlines=" << edges * 2 << '\n';
}
