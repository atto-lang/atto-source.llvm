#include "oreslang/runtime/EffectUnwind.hpp"
#include <array>
#include <cstdlib>
#include <iostream>

using oreslang::EffectKind;
using oreslang::EffectStatus;
using K = EffectKind;
static void check(bool b) { if (!b) std::abort(); }
struct Event { EffectStatus status; unsigned index; unsigned* count; unsigned* trace; };
static EffectStatus callback(void* p) noexcept {
    auto& e = *static_cast<Event*>(p);
    e.trace[(*e.count)++] = e.index;
    return e.status;
}
static unsigned rank(K k) { return static_cast<unsigned>(k); }
static bool eq(EffectStatus a, EffectStatus b) { return a.kind == b.kind && a.code == b.code; }
static EffectStatus event(unsigned kind, unsigned id) {
    return {static_cast<K>(kind), kind == 0 ? 0u : id};
}

template<unsigned Cap> static unsigned exercise() {
    unsigned cases = 0;
    for (unsigned n = 0, words = 1; n <= 4; ++n, words *= 4)
    for (unsigned word = 0; word < words; ++word)
    for (unsigned initial = 0; initial < 5; ++initial) {
        oreslang::EffectUnwind<4, Cap> frame;
        std::array<Event,4> events{};
        std::array<unsigned,4> trace{};
        std::array<EffectStatus,5> original{}, effective{};
        unsigned count = 0, digits = word;
        original[0] = effective[0] = event(initial, 100);
        for (unsigned i = 0; i < n; ++i) {
            auto status = event(digits % 4, i+1); digits /= 4;
            events[i] = {status,i+1,&count,trace.data()};
            check(frame.push(callback,&events[i]));
            original[n-i] = status;
            effective[n-i] = status;
            if (status.kind == K::Throw || status.kind == K::Raise) effective[n-i].kind = K::Panic;
        }
        // Batch oracle: first maximum, losing failures admitted when they lose.
        unsigned winner = 0;
        for (unsigned i = 1; i <= n; ++i)
            if (rank(effective[i].kind) > rank(effective[winner].kind)) winner = i;
        std::array<unsigned,5> losers{};
        unsigned total = 0;
        for (unsigned t = 1; t <= n; ++t) {
            if (effective[t].kind == K::Return) continue;
            unsigned prior = 0;
            for (unsigned i = 1; i < t; ++i)
                if (rank(effective[i].kind) > rank(effective[prior].kind)) prior = i;
            if (rank(effective[t].kind) > rank(effective[prior].kind)) {
                if (effective[prior].kind != K::Return) losers[total++] = prior;
            } else losers[total++] = t;
        }
        auto got = frame.finish_guest(original[0]);
        check(eq(got.primary.effective,effective[winner]));
        check(eq(got.primary.origin,original[winner]));
        check(got.secondary_count == (total < Cap ? total : Cap));
        check(got.overflow_count == total - got.secondary_count);
        for (unsigned i = 0; i < got.secondary_count; ++i) {
            check(eq(got.secondary[i].effective,effective[losers[i]]));
            check(eq(got.secondary[i].origin,original[losers[i]]));
        }
        check(count == n && frame.remaining() == 0);
        for (unsigned i = 0; i < n; ++i) check(trace[i] == n-i);
        check(frame.finish().primary.kind == K::Fatal);
        check(!frame.push(callback,&events[0]));
        check(count == n);
        ++cases;
    }
    return cases;
}
int main() {
    auto cases = exercise<0>() + exercise<1>() + exercise<2>() + exercise<4>();
    // Legacy finish remains distinct and shares the once-only frame guard.
    unsigned count=0, trace=0;
    Event e{{K::Panic,55},1,&count,&trace};
    oreslang::EffectUnwind<1> legacy;
    check(legacy.push(callback,&e));
    check(legacy.finish({K::Raise,44}).primary.kind == K::Raise);
    check(legacy.finish_guest().primary.effective.kind == K::Fatal && count == 1);
    // All byte tags, malformed Return, and non-guest ProcessExit fail closed.
    for (unsigned raw=0; raw<256; ++raw) {
        oreslang::EffectUnwind<0> frame;
        auto got=frame.finish_guest(event(raw,42));
        check(got.primary.effective.kind == (raw < 6 ? static_cast<K>(raw) : K::Fatal));
        check(got.primary.origin.kind == static_cast<K>(raw));
    }
    oreslang::EffectUnwind<0> malformed;
    check(malformed.finish_guest({K::Return,1}).primary.effective.kind == K::Fatal);
    std::cout << cases << " safe cleanup histories; 256 tags; legacy and malformed controls\n";
}
